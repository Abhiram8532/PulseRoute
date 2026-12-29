#include "pulseroute/pulse.hpp"
#include <algorithm>
#include <cmath>
#include <utility>
namespace pulse {
void Queue::reindex() {
  earliest_ = 0;
  for (size_t i = 1; i < pending_.size(); ++i)
    if (pending_[i].deadline < pending_[earliest_].deadline)
      earliest_ = i;
}
void Queue::erase_at(size_t index) {
  pending_.erase(pending_.begin() + index);
  if (index == earliest_)
    reindex();
  else if (index < earliest_)
    --earliest_;
}
void Queue::retire(uint32_t stream) {
  if (service_.empty())
    return;
  auto it = service_.find(stream);
  if (!--it->second.queued)
    service_.erase(it);
  if (service_.empty())
    virtual_time_ = 0;
}
void Queue::expire(Time now) {
  if (pending_.empty() || earliest_deadline() > now)
    return;
  stats_.expired += std::erase_if(pending_, [&](const Message &m) {
    if (m.deadline > now)
      return false;
    retire(m.stream);
    return true;
  });
  reindex();
}
Admission Queue::try_push(const Message &m, Time now) { return admit(m, now); }
Admission Queue::try_push(Message &&m, Time now) {
  return admit(std::move(m), now);
}
template <class M> Admission Queue::admit(M &&m, Time now) {
  expire(now);
  if (m.packet.data.empty() || m.packet.data.size() > max_payload ||
      (m.packet.kind != Kind::data && m.packet.kind != Kind::reliable) ||
      !m.priority || !std::isfinite(m.utility) || m.utility < 0 ||
      m.deadline <= now) {
    ++stats_.rejected;
    return Admission::invalid;
  }
  bool replaced = false;
  if (m.replacement_key) {
    auto old =
        std::find_if(pending_.begin(), pending_.end(), [&](const auto &item) {
          return item.stream == m.stream &&
                 item.replacement_key == m.replacement_key;
        });
    if (old != pending_.end()) {
      erase_at(old - pending_.begin());
      ++stats_.replaced;
      replaced = true;
    }
  }
  if (pending_.size() >= capacity_) {
    ++stats_.rejected;
    return Admission::full;
  }
  pending_.push_back(std::forward<M>(m));
  if (!service_.empty() && !replaced)
    ++service_.try_emplace(pending_.back().stream, Service{virtual_time_})
          .first->second.queued;
  if (pending_.size() == 1 ||
      pending_.back().deadline < pending_[earliest_].deadline)
    earliest_ = pending_.size() - 1;
  pending_.back().queued_at = now;
  return replaced ? Admission::replaced : Admission::accepted;
}
std::optional<Message> Queue::take(Policy policy, Time now, uint32_t rate) {
  return take(policy, now, Budget{rate});
}
Time Queue::earliest_deadline() const {
  return pending_.empty() ? Time::max() : pending_[earliest_].deadline;
}
static bool eligible(const Message &m, const Budget &budget) {
  return m.packet.data.size() + 12 <= budget.bytes &&
         (budget.allow_reliable || m.packet.kind != Kind::reliable);
}
bool Queue::fits(const Budget &budget, Policy policy) const {
  uint32_t previous = 0;
  for (const auto &m : pending_) {
    if (policy == Policy::adaptive_v2 && m.fragment_group &&
        previous == m.fragment_group)
      continue;
    previous = m.fragment_group;
    if (eligible(m, budget))
      return true;
  }
  return false;
}

const Message *Queue::adaptive_v2(Time now, Budget b) const {
  if (options_.fixed_estimates) {
    b.bps = 384000;
    b.delay_ms = b.timeout_ratio = b.jitter_ms = 0;
    b.rto_ms = 200;
  }
  auto ms = [](Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
  };
  const Message *best = nullptr, *oldest = nullptr, *fallback = nullptr;
  double top = -1, least_late = 0;
  const bool fair = options_.fairness_interval &&
                    since_fair_ >= options_.fairness_interval - 1;
  for (size_t i = 0; i < pending_.size();) {
    const auto &m = pending_[i++];
    // A short final fragment cannot earn a whole message's utility on its own.
    size_t bytes = 12 + m.packet.data.size(), count = 1;
    while (m.fragment_group && i < pending_.size() &&
           pending_[i].fragment_group == m.fragment_group) {
      bytes += 12 + pending_[i++].packet.data.size();
      ++count;
    }
    if (!eligible(m, b))
      continue;
    const double left = ms(m.deadline - now);
    const double eta = b.delay_ms + 8000.0 * bytes / std::max(1u, b.bps);
    const double slack = left - eta;
    if (slack < 0) {
      if (!fallback || -slack < least_late) {
        fallback = &m;
        least_late = -slack;
      }
      continue;
    }
    if (fair && now - m.queued_at >= options_.max_wait &&
        (!oldest || m.queued_at < oldest->queued_at))
      oldest = &m;
    double loss = b.timeout_ratio;
    if (b.allow_retry && m.packet.kind == Kind::reliable && slack >= b.rto_ms)
      loss *= loss;
    const double margin = slack + 1;
    const double confidence = margin / (margin + b.jitter_ms / 2);
    const double freshness =
        options_.decay
            ? 0.5 + 0.5 * left / std::max(left, ms(m.deadline - m.queued_at))
            : 1;
    const double value = m.utility > 0 ? m.utility : m.priority;
    const double success = count == 1 ? 1 - loss : std::pow(1 - loss, count);
    const double score =
        value * (freshness * confidence * success * (1 + eta / left) / bytes);
    if (score > top) {
      top = score;
      best = &m;
    }
  }
  if (oldest)
    return oldest;
  return best ? best : fallback;
}
const Message *Queue::candidate(Policy policy, Time now,
                                const Budget &budget) const {
  if (!budget.bps)
    throw std::invalid_argument("zero rate");
  if (pending_.empty())
    return {};
  if (policy == Policy::edf && eligible(pending_[earliest_], budget))
    return &pending_[earliest_];
  if (policy == Policy::adaptive_v2)
    return adaptive_v2(now, budget);
  if (policy == Policy::wfq) {
    // Self-clocked fair queueing. Charge wire bytes, including the header.
    if (service_.empty()) {
      for (const auto &m : pending_)
        ++service_.try_emplace(m.stream, Service{virtual_time_})
              .first->second.queued;
    }
    for (auto &[id, state] : service_)
      state.considered = false;
    const Message *best = nullptr;
    double first = 0;
    auto remaining = service_.size();
    for (const auto &m : pending_) {
      if (!eligible(m, budget))
        continue;
      auto &state = service_.at(m.stream);
      if (state.considered)
        continue;
      state.considered = true;
      double finish = state.finish + (m.packet.data.size() + 12.0) / m.priority;
      if (!best || finish < first) {
        first = finish;
        best = &m;
      }
      if (!--remaining)
        break;
    }
    return best;
  }
  // Prefer feasible messages, then reward value per byte and small slack.
  auto score = [&](const Message &m) {
    double bytes = m.packet.data.size() + 12;
    double remaining = std::chrono::duration<double>(m.deadline - now).count();
    double cost = 8 * bytes / budget.bps + budget.delay_ms / 1000;
    if (cost > remaining)
      return -cost;
    // Credit one extra opportunity only if a retry can still arrive.
    double loss = budget.timeout_ratio;
    if (budget.allow_retry && m.packet.kind == Kind::reliable &&
        remaining >= cost + budget.rto_ms / 1000)
      loss *= loss;
    return (m.utility > 0 ? m.utility : m.priority) * (1 - loss) *
           (1 + cost / remaining) / bytes;
  };
  auto best = pending_.end();
  double best_score = 0;
  for (auto i = pending_.begin(); i != pending_.end(); ++i) {
    if (!eligible(*i, budget))
      continue;
    if (policy == Policy::fifo)
      return &*i;
    if (best == pending_.end()) {
      best = i;
      if (policy == Policy::adaptive)
        best_score = score(*i);
      continue;
    }
    bool better = false;
    switch (policy) {
    case Policy::adaptive_v2:
    case Policy::wfq: // Handled above.
    case Policy::fifo:
      break;
    case Policy::priority:
      better = i->priority > best->priority;
      break;
    case Policy::edf:
      better = i->deadline < best->deadline;
      break;
    case Policy::adaptive:
      if (double value = score(*i); value > best_score) {
        best_score = value;
        better = true;
      }
      break;
    }
    if (better)
      best = i;
  }
  if (best == pending_.end())
    return {};
  return &*best;
}
std::optional<Message> Queue::take(Policy policy, Time now,
                                   const Budget &budget) {
  expire(now);
  auto chosen = candidate(policy, now, budget);
  if (!chosen)
    return {};
  return take_selected(policy, chosen);
}
Message Queue::take_selected(Policy policy, const Message *chosen) {
  auto best = pending_.begin() + (chosen - pending_.data());
  if (policy == Policy::wfq) {
    auto &finish = service_.at(best->stream).finish;
    finish += (best->packet.data.size() + 12.0) / best->priority;
    virtual_time_ = std::max(virtual_time_, finish);
  }
  if (policy == Policy::adaptive_v2 && options_.fairness_interval)
    since_fair_ = (since_fair_ + 1) % options_.fairness_interval;
  auto m = std::move(*best);
  erase_at(best - pending_.begin());
  retire(m.stream);
  return m;
}
} // namespace pulse

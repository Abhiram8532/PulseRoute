#include "pulseroute/pulse.hpp"
#include <algorithm>
#include <cmath>
#include <set>
namespace pulse {
void Queue::retire_idle_streams() {
  if (service_.empty())
    return;
  std::set<uint32_t> active;
  for (const auto &m : pending_)
    active.insert(m.stream);
  std::erase_if(service_, [&](const auto &entry) {
    return !active.contains(entry.first);
  });
  if (active.empty())
    virtual_time_ = 0;
}
void Queue::expire(Time now) {
  auto removed = std::erase_if(
      pending_, [now](const Message &m) { return m.deadline <= now; });
  stats_.expired += removed;
  if (removed)
    retire_idle_streams();
}
Admission Queue::try_push(const Message &m, Time now) {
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
      pending_.erase(old);
      ++stats_.replaced;
      replaced = true;
    }
  }
  if (pending_.size() >= capacity_) {
    ++stats_.rejected;
    return Admission::full;
  }
  if (!service_.empty())
    service_.try_emplace(m.stream, virtual_time_);
  pending_.push_back(m);
  pending_.back().queued_at = now;
  return replaced ? Admission::replaced : Admission::accepted;
}
std::optional<Message> Queue::take(Policy policy, Time now, uint32_t rate) {
  return take(policy, now, Budget{rate});
}
Time Queue::earliest_deadline() const {
  Time result = Time::max();
  for (auto &m : pending_)
    result = std::min(result, m.deadline);
  return result;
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
  if (policy == Policy::adaptive_v2)
    return adaptive_v2(now, budget);
  if (policy == Policy::wfq) {
    // Self-clocked fair queueing. Charge wire bytes, including the header.
    std::set<uint32_t> considered;
    const Message *best = nullptr;
    double first = 0;
    for (const auto &m : pending_) {
      if (!eligible(m, budget) || !considered.insert(m.stream).second)
        continue;
      auto it = service_.find(m.stream);
      double start = it == service_.end() ? virtual_time_ : it->second;
      double finish = start + (m.packet.data.size() + 12.0) / m.priority;
      if (!best || finish < first) {
        first = finish;
        best = &m;
      }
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
  for (auto i = pending_.begin(); i != pending_.end(); ++i) {
    if (!eligible(*i, budget))
      continue;
    if (best == pending_.end()) {
      best = i;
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
      better = score(*i) > score(*best);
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
  auto best = pending_.begin() + (chosen - pending_.data());
  if (policy == Policy::wfq) {
    for (const auto &item : pending_)
      service_.try_emplace(item.stream, virtual_time_);
    auto &finish = service_.at(best->stream);
    finish += (best->packet.data.size() + 12.0) / best->priority;
    virtual_time_ = std::max(virtual_time_, finish);
  }
  if (policy == Policy::adaptive_v2 && options_.fairness_interval)
    since_fair_ = (since_fair_ + 1) % options_.fairness_interval;
  auto m = std::move(*best);
  pending_.erase(best);
  retire_idle_streams();
  return m;
}
} // namespace pulse

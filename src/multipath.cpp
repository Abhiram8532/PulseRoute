#include "pulseroute/multipath.hpp"
namespace pulse {
namespace {
bool fits(const Message &m, const Budget &b) {
  return m.packet.data.size() + 12 <= b.bytes &&
         (m.packet.kind != Kind::reliable || b.allow_reliable);
}
double eta_ms(const Message &m, const Budget &b) {
  return b.delay_ms + 8000.0 * (m.packet.data.size() + 12) / b.bps;
}
double remaining(const Message &m, Time now) {
  return std::chrono::duration<double, std::milli>(m.deadline - now).count();
}
// Prefer on-time delivery, then expected utility per byte. Break ties by
// arrival time, discounting paths with little spare congestion credit.
double rank(const Message &m, Time now, const Budget &b, const Congestion &cc) {
  double eta = eta_ms(m, b);
  double left = remaining(m, now);
  if (eta > left)
    return -eta;
  double load = 1.0 - double(b.bytes) / cc.cwnd();
  return (m.utility > 0 ? m.utility : m.priority) * (1.0 - b.timeout_ratio) /
         ((m.packet.data.size() + 12) * (1 + eta / left) * (1 + load));
}
} // namespace
Multipath::Multipath(Routing mode, Policy policy, SchedulerOptions options,
                     std::string probe_payload)
    : mode_(mode), policy_(policy), queue_(128, options),
      probe_payload_(std::move(probe_payload)) {
  if (probe_payload_.empty() || probe_payload_.size() > max_payload)
    throw std::invalid_argument("invalid probe size");
  for (auto &r : routes_)
    r.window = Window(0, 200ms, RetryPolicy::until_deadline,
                      policy_ == Policy::adaptive_v2 ? Feedback::extended
                                                     : Feedback::deadline,
                      options.low_latency);
}
bool Multipath::enabled(size_t i) const {
  return joined_[i] &&
         mode_ != (i == 0 ? Routing::secondary : Routing::primary);
}
Budget Multipath::budget(size_t i) const {
  auto &path = routes_[i];
  auto b = path.window.budget();
  if (!path.window.monitor().samples())
    b.delay_ms = 10;
  else if (mode_ == Routing::predictive) {
    const auto &net = path.window.monitor();
    b.delay_ms = (net.forecast_ms() + net.jitter_ms()) / 2;
    b.timeout_ratio = net.recent_timeout();
  }
  b.allow_retry = true;
  return b;
}
Admission Multipath::submit(Message m, Time now) {
  if (m.packet.id & probe_bit || pending_.contains(m.packet.id))
    return Admission::invalid;
  return queue_.try_push(std::move(m), now);
}
void Multipath::acknowledge(size_t i, const Packet &p, Time now) {
  auto &r = routes_.at(i);
  if (!enabled(i) || p.kind != Kind::ack)
    return;
  bool outstanding = r.window.outstanding(p.id);
  if (outstanding || policy_ == Policy::adaptive_v2)
    r.window.acknowledge(p, now);
  if (p.id & probe_bit) {
    if (!outstanding)
      return;
    if (!r.up)
      ++r.recoveries;
    r.up = true;
    r.misses = 0;
    r.probe = 0;
    return;
  }
  auto entry = pending_.find(p.id);
  // A late ACK may complete a message after migration. Do not credit
  // RTT or release the old attempt twice, or accept ACKs on unused paths.
  if (entry == pending_.end() || !entry->second.attempts[i])
    return;
  if (now < entry->second.message.deadline)
    ++stats_.confirmed;
  else
    ++stats_.expired;
  // Keep the sibling's byte charge until its own ACK, expiry or timeout.
  // Removing the logical entry prevents any more retries.
  pending_.erase(entry);
}
void Multipath::update(Time now) {
  queue_.expire(now);
  for (size_t i = 0; i < 2; ++i) {
    auto &r = routes_[i];
    r.window.advance(now);
    if (r.probe && !r.window.outstanding(r.probe)) {
      r.probe = 0;
      if (++r.misses >= 2 && r.up) {
        r.up = false;
        ++r.failures;
        for (auto &[id, d] : pending_)
          r.window.cancel(id);
      }
    }
  }
  for (auto it = pending_.begin(); it != pending_.end();) {
    auto &d = it->second;
    if (d.message.deadline <= now)
      ++stats_.expired;
    else if (d.retries >= 3 && !routes_[0].window.outstanding(it->first) &&
             !routes_[1].window.outstanding(it->first))
      ++stats_.exhausted;
    else {
      ++it;
      continue;
    }
    it = pending_.erase(it);
  }
}
void Multipath::start_probe(size_t i, Time now,
                            std::vector<Transmission> &out) {
  auto &r = routes_[i];
  auto b = budget(i);
  if (r.probe || now < r.probe_due || now < r.window.control().ready() ||
      b.bytes < 12 + probe_payload_.size() || !b.allow_reliable)
    return;
  auto &mon = r.window.monitor();
  auto wait =
      mon.samples() && r.up ? std::clamp(2 * mon.rto(), 150ms, 2000ms) : 800ms;
  r.probe = probe_bit | (++sequence_[i] << 1) | uint32_t(i);
  r.probe_due = now + 250ms;
  Message ping{{r.probe, probe_payload_, Kind::reliable}, now + wait + 1s, 1};
  r.window.track(ping, now, 0, wait, true);
  out.push_back({i, ping.packet, Reason::probe, 0});
}
std::vector<Transmission> Multipath::poll(Time now) {
  std::vector<Transmission> out;
  poll_into(now, out);
  return out;
}
void Multipath::poll_into(Time now, std::vector<Transmission> &out) {
  out.clear();
  update(now);
  deferred_ = {now, now};
  for (size_t i = 0; i < 2; ++i)
    if (enabled(i))
      start_probe(i, now, out);
  // Each path can spend at most one pacing opportunity per event.
  for (int slot = 0; slot < 2; ++slot) {
    struct Choice {
      size_t path;
      double score;
      Delivery *retry;
      const Message *selected = nullptr;
    };
    std::optional<Choice> best;
    for (size_t i = 0; i < 2; ++i) {
      auto &r = routes_[i];
      auto &cc = r.window.control();
      if (!enabled(i) || !r.up || cc.ready() > now)
        continue;
      auto b = budget(i);
      for (auto &[id, d] : pending_) {
        if (routes_[0].window.outstanding(id) ||
            routes_[1].window.outstanding(id) || !fits(d.message, b))
          continue;
        double score = rank(d.message, now, b, cc);
        if (i == d.last)
          score -= std::abs(score) * 0.25;
        if (!best || !best->retry || score > best->score)
          best = Choice{i, score, &d};
      }
      if (best && best->retry)
        continue;
      if (pending_.size() >= 512)
        b.allow_reliable = false;
      if (auto m = queue_.candidate(policy_, now, b)) {
        // A ready but late link must not steal work from a path that
        // can still deliver once its pacing interval ends.
        size_t other = 1 - i;
        auto ready = routes_[other].window.control().ready();
        auto alt = budget(other);
        if (eta_ms(*m, b) > remaining(*m, now) && enabled(other) &&
            routes_[other].up && ready > now && fits(*m, alt) &&
            eta_ms(*m, alt) <= remaining(*m, ready)) {
          deferred_[i] = ready;
          continue;
        }
        auto score = rank(*m, now, b, cc);
        if (!best || score > best->score)
          best = Choice{i, score, nullptr, m};
      }
    }
    if (!best)
      break;
    auto i = best->path;
    auto &w = routes_[i].window;
    if (auto d = best->retry) {
      if (d->last != i)
        ++stats_.rerouted;
      d->last = i;
      ++d->retries;
      auto attempt = d->attempts[i]++;
      auto timeout =
          std::min(NetworkMonitor::max_rto, w.monitor().rto() * (1 << attempt));
      w.track(d->message, now, attempt, timeout);
      out.push_back({i, d->message.packet, Reason::retry, attempt});
      continue;
    }
    // No queue mutation since candidate selection, even when both routes
    // were scored. Commit the winner without ranking the queue again.
    auto m = queue_.take_selected(policy_, best->selected);
    auto &p = m.packet;
    w.track(m, now);
    if (p.kind != Kind::reliable) {
      out.push_back({i, std::move(p), Reason::original, 0});
      continue;
    }
    out.push_back({i, p, Reason::original, 0});
    const auto id = p.id;
    auto &d = pending_.emplace(id, Delivery{std::move(m)}).first->second;
    d.attempts[i] = 1;
    d.last = i;
    auto j = 1 - i;
    auto &other = routes_[j];
    auto alt = budget(j);
    const auto &original = d.message;
    bool duplicate = mode_ == Routing::redundant;
    if (mode_ == Routing::predictive) {
      const auto primary = budget(i);
      const auto retry_eta = primary.rto_ms + eta_ms(original, primary);
      duplicate =
          primary.timeout_ratio >= 0.03 || retry_eta > remaining(original, now);
    }
    if (duplicate && enabled(j) && original.priority >= 80 &&
        original.packet.data.size() <= 256 && other.up &&
        other.window.control().ready() <= now && fits(original, alt) &&
        eta_ms(original, alt) <= remaining(original, now)) {
      other.window.track(original, now);
      out.push_back({j, original.packet, Reason::replica, 0});
      ++stats_.replicas;
      d.attempts[j] = 1;
    }
  }
}
Time Multipath::wake(Time now) {
  Time next = queue_.earliest_deadline();
  for (auto &[id, d] : pending_)
    next = std::min(next, d.message.deadline);
  for (size_t i = 0; i < 2; ++i) {
    if (!enabled(i))
      continue;
    auto &r = routes_[i];
    auto b = budget(i);
    auto ready = std::max(now, r.window.control().ready());
    next = std::min(next, r.window.wake(queue_, Time::max(), policy_));
    if (!r.probe && b.bytes >= 12 + probe_payload_.size() && b.allow_reliable)
      next = std::min(next, std::max(ready, r.probe_due));
    if (!r.up)
      continue;
    for (auto &[id, d] : pending_)
      if (!routes_[0].window.outstanding(id) &&
          !routes_[1].window.outstanding(id) && fits(d.message, b))
        next = std::min(next, ready);
    if (pending_.size() >= 512)
      b.allow_reliable = false;
    if (queue_.fits(b, policy_))
      next = std::min(next, std::max(ready, deferred_[i]));
  }
  return next;
}
PathReceiver::Result PathReceiver::accept(const Packet &p) {
  if (p.kind == Kind::ack)
    return {false, {}};
  bool deliver = !(p.id & probe_bit) && seen_.insert(p.id).second;
  if (p.kind == Kind::reliable)
    return {deliver, Packet{p.id, "", Kind::ack}};
  return {deliver, {}};
}
} // namespace pulse

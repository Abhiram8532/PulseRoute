#include "pulseroute/reliability.hpp"
namespace pulse {
Budget Window::budget() const {
  return {control_.pacing_bps(monitor_),
          control_.available(),
          monitor_.srtt_ms() / 2,
          monitor_.timeout_ratio(),
          double(monitor_.rto().count()),
          pending_.size() < 256,
          limit_ > 0,
          monitor_.jitter_ms()};
}
namespace {
constexpr auto horizon = 2s;
constexpr uint32_t probe_mask = 1u << 31;
} // namespace
std::optional<Packet> Window::probe(Time now, std::string_view payload) {
  // Under extreme pacing limits never spend successive slots on probes.
  if (!extended_ || (sequence_ && dispatched == at_probe_) ||
      now < probe_due_ || now < control_.ready() || pending_.size() >= 256 ||
      control_.available() < payload.size() + 12 || payload.empty() ||
      payload.size() > max_payload || sequence_ == probe_mask - 1)
    return {};
  Packet packet{probe_mask | ++sequence_, std::string(payload), Kind::reliable};
  track({packet, now + horizon, 1}, now, 0, horizon, true);
  at_probe_ = dispatched;
  ++probes_sent;
  probe_due_ = now + 250ms;
  return packet;
}
void Window::late_sample(const Congestion::Flight &f, Time now) {
  if (now - f.sent > horizon)
    return;
  monitor_.on_ack(now - f.sent, false, true);
  control_.observe_delivery(f, now, true);
  ++late_samples;
}
void Window::expire_packet(uint32_t id, const Pending &p, Time now) {
  if (p.flight)
    control_.release(*p.flight);
  if (extended_ && p.probe) {
    ++probes_lost;
    return;
  }
  ++expired;
  // Keep only unambiguous timing metadata, never payload or flight credit.
  if (extended_ && p.flight && !p.retries && now - p.flight->sent <= horizon) {
    if (history_.size() >= 256) {
      auto oldest = std::min_element(history_.begin(), history_.end(),
                                     [](const auto &a, const auto &b) {
                                       return a.second.sent < b.second.sent;
                                     });
      history_.erase(oldest);
    }
    history_.emplace(id, *p.flight);
  }
}
void Window::cancel(uint32_t id) {
  auto i = pending_.find(id);
  if (i == pending_.end())
    return;
  if (i->second.flight)
    control_.release(*i->second.flight);
  pending_.erase(i);
}
void Window::track(const Message &m, Time now, unsigned prior_attempts,
                   std::chrono::milliseconds override_rto, bool probe) {
  if (m.packet.kind == Kind::ack)
    return;
  if (m.packet.kind == Kind::reliable &&
      (pending_.size() >= 256 || pending_.contains(m.packet.id)))
    throw std::logic_error("window full or ID reused");
  auto flight = control_.charge(m.packet.data.size() + 12, now, monitor_);
  if (m.packet.kind == Kind::data) {
    // No ACK for best effort. Reserve budget for one estimated RTT.
    auto hold = std::chrono::duration<double, std::milli>(
        monitor_.samples() ? std::max(1.0, monitor_.srtt_ms()) : 100.0);
    unconfirmed_.emplace(now + std::chrono::ceil<Clock::duration>(hold),
                         flight);
    return;
  }
  auto rto = override_rto > 0ms ? override_rto : monitor_.rto();
  // A converged RTO on a stable link can be just 1 ms above SRTT.
  // Allow modest scheduling jitter before declaring an isolated loss.
  // A genuine gap can still be detected independently by observe_gap().
  if (low_latency_ && !probe && !prior_attempts && override_rto <= 0ms &&
      monitor_.samples()) {
    auto guard = std::chrono::duration<double, std::milli>(
        monitor_.srtt_ms() + std::max(10.0, 2 * monitor_.jitter_ms()));
    rto = std::clamp(std::chrono::ceil<std::chrono::milliseconds>(guard), rto,
                     NetworkMonitor::max_rto);
  }
  pending_.emplace(m.packet.id,
                   Pending{m, now + rto, rto, flight, prior_attempts, probe});
}
Time Window::next() const {
  Time result = Time::max();
  for (auto &[id, p] : pending_) {
    result = std::min(result, p.message.deadline);
    if (p.flight)
      result = std::min(result, p.due);
  }
  return result;
}
Window::Pending *Window::retry() {
  Pending *best = nullptr;
  for (auto &[id, p] : pending_) {
    if (p.flight || p.suppressed ||
        p.message.packet.data.size() + 12 > control_.available())
      continue;
    if (!best || p.message.deadline < best->message.deadline)
      best = &p;
  }
  return best;
}
Time Window::wake(const Queue &q, Time application_ready, Policy policy) {
  auto when = std::min(next(), q.earliest_deadline());
  if (!unconfirmed_.empty())
    when = std::min(when, unconfirmed_.begin()->first);
  if (retry())
    when = std::min(when, control_.ready());
  else if (q.fits(budget(), policy))
    when = std::min(when, std::max(application_ready, control_.ready()));
  return when;
}
// Three separately acknowledged, later transmissions indicate a gap.
// Use the send serial, not the application ID or the scheduled order. Allow
// a reordering interval and leave timeout accounting to update(), so an ACK
// in the same receive batch can still cancel the loss signal.
void Window::observe_gap(const Congestion::Flight &acked, Time now) {
  const auto srtt = monitor_.srtt_ms();
  auto guard = std::chrono::duration<double, std::milli>(
      std::max({5.0, 1.125 * srtt, srtt + 2 * monitor_.jitter_ms()}));
  for (auto &[id, older] : pending_) {
    if (!older.flight || older.probe || older.retries ||
        older.flight->serial >= acked.serial || ++older.later_acks != 3)
      continue;
    const auto earliest =
        older.flight->sent + std::chrono::ceil<Clock::duration>(guard);
    older.due = std::min(older.due, std::max(earliest, now));
  }
}
void Window::acknowledge(const Packet &packet, Time now) {
  if (packet.kind != Kind::ack)
    return;
  auto i = pending_.find(packet.id);
  if (i == pending_.end()) {
    auto previous = history_.extract(packet.id);
    if (previous)
      late_sample(previous.mapped(), now);
    return;
  }
  auto &p = i->second;
  if (now >= p.message.deadline) {
    expire_packet(packet.id, p, now);
    auto previous = history_.extract(packet.id);
    if (previous)
      late_sample(previous.mapped(), now);
  } else {
    if (p.flight) {
      monitor_.on_ack(now - p.flight->sent, p.retries != 0, extended_);
      if (low_latency_ && !p.probe && !p.retries)
        observe_gap(*p.flight, now);
      if (p.probe)
        control_.release(*p.flight);
      else
        control_.confirm(*p.flight, now, p.retries == 0);
    }
    // Late ACKs while a retry is queued complete the message. The original
    // attempt was already counted as timed out and released.
    if (extended_ && p.probe)
      ++probe_acks;
    else
      ++acked;
  }
  pending_.erase(i);
}
void Window::update(Time now) {
  while (!unconfirmed_.empty() && unconfirmed_.begin()->first <= now) {
    control_.release(unconfirmed_.begin()->second);
    unconfirmed_.erase(unconfirmed_.begin());
  }
  for (auto i = pending_.begin(); i != pending_.end();) {
    auto &p = i->second;
    if (now >= p.message.deadline) {
      expire_packet(i->first, p, now);
    } else if (p.flight && now >= p.due) {
      control_.timeout(*p.flight);
      monitor_.on_timeout();
      p.flight.reset();
      if (p.retries < limit_) {
        ++i;
        continue;
      }
      ++exhausted;
    } else {
      ++i;
      continue;
    }
    i = pending_.erase(i);
  }
}
} // namespace pulse

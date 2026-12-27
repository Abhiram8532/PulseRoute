#include "pulseroute/session.hpp"
#include <iostream>
#include <thread>

using namespace pulse;
namespace {
constexpr auto v2 = Policy::adaptive_v2;
constexpr Time t{};

void check(bool ok) {
  if (!ok)
    throw std::runtime_error("adaptive scheduler invariant failed");
}
void feedback() {
  Window w(1, 200ms, RetryPolicy::until_deadline, Feedback::extended);
  for (unsigned id : {1u, 2u}) {
    const auto start = t + id * 1s;
    w.track({{id, "a", Kind::reliable}, start + 20ms, 1}, start);
    if (id == 1)
      w.advance(start + 20ms);
    Packet ack{id, "", Kind::ack};
    w.acknowledge(ack, start + 600ms);
    w.acknowledge(ack, start + 601ms);
    check(w.late_samples == id && w.expired == id && !w.acked &&
          !w.control().inflight() && w.empty());
  }
  check(w.monitor().samples() == 2 && w.monitor().srtt_ms() == 600 &&
        w.control().delivery_bps() > 0 && w.control().cwnd() == 4800);
  w.track({{3, "a", Kind::reliable}, t + 3100ms, 1}, t + 3s);
  w.advance(t + 3200ms);
  w.acknowledge({3, "", Kind::ack}, t + 6s);
  check(w.monitor().samples() == 2);
  // A retransmitted fragment is ambiguous, even if the ACK arrives late.
  w.track({{4, "a", Kind::reliable}, t + 6200ms, 1}, t + 6s, 0, 50ms);
  w.service(t + 6050ms, [](const Packet &) {});
  w.advance(t + 6200ms);
  w.acknowledge({4, "", Kind::ack}, t + 6300ms);
  check(w.retried == 1 && w.late_samples == 2 && !w.control().inflight());
}
void probe() {
  Window w(3, 200ms, RetryPolicy::until_deadline, Feedback::extended);
  auto packet = w.probe(t, "ping").value();
  check(packet.id & (1u << 31));
  check(w.control().inflight() == 16 && !w.probe(t + 1ms, "ping"));
  w.acknowledge({packet.id, "", Kind::ack}, t + 600ms);
  check(w.probe_acks == 1 && w.acked == 0 && w.control().delivery_bps() == 0 &&
        w.monitor().srtt_ms() == 600 && !w.control().inflight());
  check(!w.probe(t + 600ms, "ping"));
  Queue q;
  check(q.push({{1, "x"}, t + 2s, 1}, t));
  check(w.dispatch(q, t + 600ms, [](const Packet &) {}, v2));
  auto next = w.probe(t + 700ms, "ping").value();
  check(next.id != packet.id);
  w.service(t + 2700ms, [](const Packet &) { check(false); });
  check(w.probes_lost == 1 && !w.retried && !w.expired && w.empty() &&
        !w.control().inflight());
}
void ranking() {
  auto choose = [](Budget b, SchedulerOptions o = {}) {
    Queue q(4, o);
    check(q.push({{1, "x"}, t + 20ms, 100}, t));
    check(q.push({{2, "y"}, t + 1s, 1}, t));
    return q.take(v2, t, b)->packet.id;
  };
  check(choose({1000000, 1200, 50}) == 2);
  check(choose({1000000, 1200, 50}, {.fixed_estimates = true}) == 1);
  check(choose({1000000, 1200, 1}) == 1);
  for (bool decay : {true, false}) {
    Queue q(4, {.decay = decay});
    check(q.push({{1, "a"}, t + 1s, 10}, t));
    check(q.push({{2, "b"}, t + 1s, 9}, t + 800ms));
    check(q.take(v2, t + 800ms, 1000000)->packet.id == (decay ? 2u : 1u));
  }
  NetworkMonitor monitor(200ms);
  monitor.on_ack(200ms, false, true);
  monitor.on_ack(60ms, false, true);
  check(monitor.srtt_ms() > 100);
  monitor.on_ack(61ms, false, true);
  check(monitor.srtt_ms() == 61);
}
void fairness() {
  Queue q(8, {.max_wait = 10ms, .fairness_interval = 3});
  check(q.push({{1, "low"}, t + 1s, 1}, t));
  for (unsigned i = 2; i <= 4; ++i)
    check(q.push({{i, "top"}, t + 1s, 255}, t + 10ms));
  for (unsigned id : {2, 3, 1}) {
    check(q.candidate(v2, t + 20ms, Budget{1000000})->packet.id == id);
    check(q.take(v2, t + 20ms, 1000000)->packet.id == id);
  }
}
void fragments() {
  Queue q;
  Message first{{1, std::string(800, 'a')}, t + 1s, 10};
  Message last{{2, "x"}, t + 1s, 10};
  first.fragment_group = last.fragment_group = 1;
  check(q.push(first, t) && q.push(last, t));
  check(!q.fits({1000000, 40}, v2) && !q.take(v2, t, Budget{1000000, 40}));
  check(q.push({{3, "single"}, t + 1s, 1}, t));
  for (unsigned id : {3, 1, 2})
    check(q.take(v2, t, 1000000)->packet.id == id);
}
void session() {
  Client client(v2);
  SessionReceiver rx;
  client.connect(rx.port());
  std::string data(4096, 's');
  auto until = Clock::now() + 3s;
  bool submitted = false, received = false;
  while (Clock::now() < until && client.state() != State::closed) {
    client.poll();
    if (auto msg = rx.poll()) {
      check(!received && msg->payload == data);
      received = true;
    }
    if (client.state() == State::open) {
      if (!submitted) {
        check(client.send(data) == Admission::accepted);
        submitted = true;
      } else if (client.drained())
        client.close();
    }
    std::this_thread::sleep_for(1ms);
  }
  check(client.state() == State::closed && received &&
        client.window().probe_acks > 0 && client.window().acked == 6);
}
} // namespace
int main(int argc, char **argv) try {
  check(argc == 2);
  std::string_view name = argv[1];
  if (name == "feedback")
    feedback();
  else if (name == "probe")
    probe();
  else if (name == "ranking")
    ranking();
  else if (name == "fairness")
    fairness();
  else if (name == "fragments")
    fragments();
  else if (name == "session")
    session();
  else
    return 2;
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}

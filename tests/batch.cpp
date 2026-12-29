#include "../src/network_socket.hpp"
#include <iostream>

using namespace pulse;
using namespace pulse::detail;
namespace {
void check(bool ok) {
  if (!ok)
    throw std::runtime_error("batch invariant failed");
}
unsigned calls = 0;
bool inject = false;
} // namespace

// Force a short prefix, an interrupted call and one lost datagram without
// replacing the kernel's handling of successful sends.
extern "C" int __real_sendmmsg(int, mmsghdr *, unsigned, int);
extern "C" int __wrap_sendmmsg(int fd, mmsghdr *messages, unsigned count,
                               int flags) {
  ++calls;
  if (inject) {
    if (calls == 1 && count > 2)
      return __real_sendmmsg(fd, messages, 2, flags);
    if (calls == 2 || calls == 3) {
      errno = calls == 2 ? EINTR : EAGAIN;
      return -1;
    }
  }
  return __real_sendmmsg(fd, messages, count, flags);
}

namespace {
const Address local{"127.0.0.1", 0};
void transmit(bool partial) {
  UdpSocket tx(local);
  Endpoint a, b;
  inject = partial;
  for (unsigned i = 0; i < 19; ++i) {
    const auto to = tx.destination({local.ip, i % 2 ? a.port() : b.port()});
    tx.enqueue(to, {i, std::string(512, char(i))});
  }
  check(calls == (partial ? 4u : 1u));
  tx.flush();
  tx.flush();
  check(calls == (partial ? 5u : 2u));
  for (unsigned i = 0; i < 19; ++i) {
    if (partial && i == 2)
      continue;
    auto p = (i % 2 ? a : b).receive(100ms);
    check(p && p->id == i && p->data == std::string(512, char(i)));
  }
  check(!a.try_receive() && !b.try_receive());
}
void receive() {
  UdpSocket rx(local);
  Endpoint source;
  auto dest = rx.destination(rx.local());
  auto wire = encode({1, std::string(max_payload, 'a')});
  for (const auto &data : {wire + "x", std::string("bad"), wire})
    check(sendto(source.native_handle(), data.data(), data.size(), 0,
                 reinterpret_cast<const sockaddr *>(&dest.address),
                 dest.length) == ssize_t(data.size()));
  check(rx.receive_batch(3) == 3);
  for (unsigned i : {0, 1}) {
    bool invalid = false;
    try {
      rx.packet(i);
    } catch (const std::invalid_argument &) {
      invalid = true;
    }
    check(invalid);
  }
  check(rx.packet(2).data.size() == max_payload);
  check(rx.source(2).display().port == source.port());
  for (unsigned i = 0; i < 6; ++i)
    source.send(rx.local().port, {i, "reuse"});
  check(rx.receive_batch(2) == 2 && rx.packet(0).data == "reuse");
  check(rx.receive_batch(16) == 4 && rx.packet(0).id == 2 &&
        rx.packet(3).id == 5);
  check(!rx.receive_batch(16));
}
void scheduling() {
  Queue q(5);
  Time t{};
  Message m{{1, "hello"}, t + 30ms, 1, 12};
  check(q.push(m, t));
  check(q.push({{2, "x"}, t + 10ms, 2}, t));
  check(q.push({{3, "y"}, t + 10ms, 2}, t));
  check(q.earliest_deadline() == t + 10ms);
  check(q.candidate(Policy::edf, t, {100000})->packet.id == 2);
  check(q.candidate(Policy::wfq, t, {100000})->packet.id == 1);
  m.packet.id = 4;
  m.deadline = t + 5ms;
  m.packet.data = std::string(200, 'q');
  check(q.try_push(m, t) == Admission::replaced);
  check(q.earliest_deadline() == m.deadline);
  check(q.take(Policy::edf, t, Budget{100000, 20})->packet.id == 2);
  m.packet.id = 5;
  m.deadline = t + 40ms;
  check(q.try_push(m, t) == Admission::replaced);
  check(q.earliest_deadline() == t + 10ms);
  q.expire(t + 10ms);
  check(q.size() == 1 && q.stats().expired == 1 &&
        q.earliest_deadline() == m.deadline);
  check(q.take(Policy::wfq, t + 10ms, 100000)->packet.id == 5);
  check(!q.size() && q.earliest_deadline() == Time::max());
  check(q.push({{6, "x"}, t + 50ms, 1}, t + 20ms));
  check(q.take(Policy::wfq, t + 21ms, 100000)->packet.id == 6);
}
} // namespace
int main(int argc, char **argv) try {
  if (argc != 2)
    return 2;
  std::string_view mode = argv[1];
  if (mode == "transmit")
    transmit(false);
  else if (mode == "partial")
    transmit(true);
  else if (mode == "receive")
    receive();
  else if (mode == "scheduling")
    scheduling();
  else
    return 2;
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}

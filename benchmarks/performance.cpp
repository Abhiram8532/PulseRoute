// Linux benchmark driver. Compile this same file against both library
// revisions.
#include <algorithm>
#include <ctime>
#include <fstream>
#include <iostream>
#include <pulseroute/network.hpp>
#include <sys/socket.h>

using namespace pulse;
namespace {
struct Counters {
  uint64_t allocations = 0, bytes = 0, sends = 0, receives = 0;
} calls;
} // namespace

// Linker wrappers count calls made by this executable and its static library.
// They do not replace the allocator or intercept calls inside shared objects.
extern "C" {
void *__real__Znwm(size_t);
void *__wrap__Znwm(size_t n) {
  ++calls.allocations;
  calls.bytes += n;
  return __real__Znwm(n);
}
ssize_t __real_sendto(int, const void *, size_t, int, const sockaddr *,
                      socklen_t);
ssize_t __wrap_sendto(int fd, const void *buf, size_t size, int flags,
                      const sockaddr *a, socklen_t len) {
  ++calls.sends;
  return __real_sendto(fd, buf, size, flags, a, len);
}
ssize_t __real_recvfrom(int, void *, size_t, int, sockaddr *, socklen_t *);
ssize_t __wrap_recvfrom(int fd, void *buf, size_t size, int flags, sockaddr *a,
                        socklen_t *len) {
  ++calls.receives;
  return __real_recvfrom(fd, buf, size, flags, a, len);
}
int __real_sendmmsg(int, mmsghdr *, unsigned, int);
int __wrap_sendmmsg(int fd, mmsghdr *b, unsigned count, int flags) {
  ++calls.sends;
  return __real_sendmmsg(fd, b, count, flags);
}
int __real_recvmmsg(int, mmsghdr *, unsigned, int, timespec *);
int __wrap_recvmmsg(int fd, mmsghdr *b, unsigned count, int flags,
                    timespec *t) {
  ++calls.receives;
  return __real_recvmmsg(fd, b, count, flags, t);
}
}
namespace {
uint64_t cpu_ns() {
  timespec t{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t))
    throw std::runtime_error("clock");
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
auto ns(Clock::duration t) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(t).count();
}
struct Measurement {
  Time start;
  uint64_t cpu;
  Measurement() {
    calls = {};
    cpu = cpu_ns();
    start = Clock::now();
  }
  void finish(size_t operations, uint64_t digest,
              std::vector<long long> &samples) {
    auto elapsed = ns(Clock::now() - start);
    auto duration = cpu_ns() - cpu;
    auto snapshot = calls;
    std::sort(samples.begin(), samples.end());
    std::ifstream status("/proc/self/status");
    std::string key;
    size_t rss = 0;
    while (status >> key) {
      if (key == "VmHWM:") {
        status >> rss;
        break;
      }
      std::getline(status, key);
    }
    std::cout << operations << ',' << digest << ',' << elapsed << ','
              << duration << ',' << snapshot.allocations << ','
              << snapshot.bytes << ',' << rss << ',' << snapshot.sends << ','
              << snapshot.receives;
    for (auto p : {50, 95, 99}) {
      std::cout << ',';
      if (!samples.empty())
        std::cout << samples[(p * samples.size() + 99) / 100 - 1];
    }
    std::cout << '\n';
  }
};
void scheduler(Policy policy, unsigned rounds) {
  Queue queue(128);
  std::vector<long long> samples;
  uint64_t digest = 0;
  unsigned next = 1;
  Message m{{0, std::string(512, 'q')}, Time{}, 1};
  auto add = [&](Time now) {
    m.packet.id = next++;
    m.stream = m.packet.id % 8;
    m.priority = 1 + m.stream;
    m.deadline =
        now + 10ms + std::chrono::microseconds((m.packet.id * 73) % 5000);
    if (!queue.push(m, now))
      throw std::runtime_error("admission");
  };
  while (!queue.full())
    add(Time{});
  Measurement timer;
  for (unsigned n = 0; n < rounds; ++n) {
    auto now = Time{} + std::chrono::microseconds(10 * n);
    queue.expire(now);
    while (!queue.full())
      add(now);
    auto result = queue.take(policy, now, 10000000u).value();
    digest = digest * 31 + result.packet.id;
    digest = digest * 31 + ns(queue.earliest_deadline() - Time{});
  }
  timer.finish(rounds, digest, samples);
}
void loopback(unsigned peers, unsigned rounds, size_t bytes) {
  Node server({"127.0.0.1", 0}, {.listen = true}), client({"127.0.0.1", 0});
  std::vector<PeerId> ids;
  for (unsigned i = 0; i < peers; ++i)
    ids.push_back(client.connect(server.local()));
  const auto end = Clock::now() + 30s;
  unsigned clients = 0, servers = 0;
  while (clients < peers || servers < peers) {
    for (auto &e : client.poll())
      clients += e.type == EventType::connected;
    for (auto &e : server.poll())
      servers += e.type == EventType::connected;
    if (Clock::now() > end)
      throw std::runtime_error("handshake");
  }
  std::string data(bytes, 'x');
  std::vector<long long> samples;
  samples.reserve(rounds);
  uint64_t digest = 0;
  auto batch = [&](unsigned seq) {
    auto start = Clock::now();
    for (unsigned i = 0; i < peers; ++i)
      if (client.send(ids[i], data, {.stream = seq * peers + i}) !=
          Admission::accepted)
        throw std::runtime_error("send");
    unsigned received = 0;
    do {
      if (!client.poll().empty())
        throw std::runtime_error("client event");
      for (auto &e : server.poll()) {
        auto &msg = e.delivery;
        unsigned index = msg.stream - seq * peers;
        if (e.type != EventType::message || msg.payload != data ||
            index >= peers || (received & (1u << index)))
          throw std::runtime_error("delivery");
        received |= 1u << index;
      }
      if (Clock::now() > end)
        throw std::runtime_error("timeout");
    } while (received != (1u << peers) - 1 ||
             !std::all_of(ids.begin(), ids.end(),
                          [&](auto id) { return client.drained(id); }));
    digest += received;
    return ns(Clock::now() - start);
  };
  for (unsigned i = 0; i < 8; ++i)
    batch(i);
  Measurement timer;
  for (unsigned i = 0; i < rounds; ++i)
    samples.push_back(batch(i + 8));
  timer.finish(rounds * peers, digest, samples);
}
} // namespace
int main(int argc, char **argv) try {
  if (argc != 3)
    return 2;
  const std::string name = argv[1];
  const unsigned rounds = std::stoul(argv[2]);
  if (name == "single")
    loopback(1, rounds, 512);
  else if (name == "burst")
    loopback(16, rounds, 512);
  else if (name == "fragment")
    loopback(4, rounds, 4096);
  else if (name == "adaptive")
    scheduler(Policy::adaptive, rounds);
  else if (name == "adaptive_v2")
    scheduler(Policy::adaptive_v2, rounds);
  else if (name == "edf")
    scheduler(Policy::edf, rounds);
  else if (name == "wfq")
    scheduler(Policy::wfq, rounds);
  else if (name == "fifo")
    scheduler(Policy::fifo, rounds);
  else
    return 2;
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}

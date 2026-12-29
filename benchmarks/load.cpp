// Open-loop load client for the public pulse_node echo server.
#include "../apps/args.hpp"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <pulseroute/network.hpp>
#include <system_error>

using namespace pulse;
using namespace std::chrono;
namespace {
void wait_until_ready(Node &client, Time deadline) {
  const auto remaining = std::min(client.wake(), deadline) - Clock::now();
  if (remaining <= 0ns)
    return;
  const auto ns = ceil<nanoseconds>(remaining).count();
  timespec wait{ns / 1000000000, ns % 1000000000};
  pollfd fd{client.native_handle(), POLLIN, 0};
  if (ppoll(&fd, 1, &wait, nullptr) < 0 && errno != EINTR)
    throw std::system_error(errno, std::generic_category(), "ppoll");
}

double ms(Clock::duration elapsed) {
  return duration<double, std::milli>(elapsed).count();
}

struct Sample {
  Time sent{};
  bool received = false;
};

// Verify the stream ID independently of the envelope, including embedded
// zero bytes. Each request has a unique ID across all sessions in the run.
void stamp(std::string &payload, uint32_t id) {
  for (unsigned i = 0; i < 4; ++i)
    payload[i] = char(id >> (8 * i));
}

struct Workload {
  int peers, bytes, hz, burst;
  milliseconds duration, deadline, drain;
  int width() const { return peers * burst; }
  Time due(Time start, int index) const {
    return start + nanoseconds(1000000000LL * (index / width()) / hz);
  }
};

double cpu_ms() {
  timespec t{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t))
    throw std::system_error(errno, std::generic_category(), "clock_gettime");
  return 1000.0 * t.tv_sec + t.tv_nsec / 1e6;
}

long peak_kib() {
  // getrusage can include a Python launcher's pre-exec high-water mark.
  std::ifstream in("/proc/self/status");
  for (std::string line; std::getline(in, line);)
    if (line.starts_with("VmHWM:"))
      return std::stol(line.substr(6));
  throw std::runtime_error("cannot read VmHWM from /proc/self/status");
}

void run(Address server, Workload w) {
  const auto ticks = (w.duration.count() * w.hz + 999) / 1000;
  if (ticks * w.width() > 2000000)
    throw std::invalid_argument("limit of 2000000 scheduled requests per run");
  const int planned = ticks * w.width();
  std::vector<Sample> samples(planned);
  std::vector<double> latencies;
  latencies.reserve(planned);
  std::string payload(w.bytes, '\0');
  for (int i = 4; i < w.bytes; ++i)
    payload[i] = char(i);
  Node client({server.ip.find(':') == std::string::npos ? "0.0.0.0" : "::", 0},
              {.reconnect = false,
               .policy = Policy::adaptive_v2,
               .scheduler = {.low_latency = true},
               .wireguard = wireguard_interface()});
  std::vector<PeerId> peers;
  std::vector<int> replies(w.peers);
  const auto opening = Clock::now();
  for (int i = 0; i < w.peers; ++i)
    peers.push_back(client.connect(server));
  int connected = 0;
  while (connected < w.peers) {
    for (auto &event : client.poll()) {
      if (event.type != EventType::connected)
        throw std::runtime_error("session failed during handshake");
      ++connected;
    }
    if (connected < w.peers)
      wait_until_ready(client, opening + 10s);
  }

  int offered = 0, accepted = 0, echoed = 0, timely = 0;
  const auto cpu_start = cpu_ms();
  const auto start = Clock::now();
  const auto end = start + w.duration;
  const auto cutoff = end + w.drain;
  const bool telemetry = std::getenv("PULSE_TELEMETRY") != nullptr;
  auto next_sample = start + 250ms;
  while (Clock::now() < cutoff) {
    // Offer one complete tick before polling to generate a true burst.
    // The absolute schedule is independent of both ACKs and application echoes.
    if (offered < planned && Clock::now() >= w.due(start, offered)) {
      const int next = offered + w.width();
      for (; offered < next; ++offered) {
        stamp(payload, offered + 1);
        const auto now = Clock::now();
        if (now >= end)
          break;
        auto result =
            client.send(peers[offered % w.peers], payload,
                        {.stream = uint32_t(offered + 1), .lifetime = 2s});
        if (result == Admission::accepted) {
          samples[offered].sent = now;
          ++accepted;
        } else if (result != Admission::full)
          throw std::runtime_error("unexpected admission result");
      }
    }
    auto events = client.poll();
    const auto received = Clock::now();
    if (received > cutoff)
      break;
    for (const auto &e : events) {
      if (e.type != EventType::message)
        throw std::runtime_error("session ended during measurement");
      const auto id = e.delivery.stream;
      if (!id || id > unsigned(offered))
        throw std::runtime_error("unknown echo ID");
      const int i = id - 1;
      auto &s = samples[i];
      stamp(payload, id);
      if (s.sent == Time{} || s.received || e.peer != peers[i % w.peers] ||
          payload != e.delivery.payload)
        throw std::runtime_error("duplicate, misrouted or corrupt echo");
      s.received = true;
      ++echoed;
      ++replies[i % w.peers];
      timely += received <= w.due(start, i) + w.deadline;
      latencies.push_back(ms(received - s.sent));
    }
    if (telemetry && received >= next_sample) {
      double srtt = 0;
      uint64_t retries = 0;
      for (auto peer : peers) {
        const auto path = client.info(peer).value().paths[0];
        srtt += path.srtt_ms;
        retries += path.retry_packets;
      }
      std::cerr << "sample," << ms(received - start) << ',' << offered << ','
                << accepted << ',' << echoed << ',' << timely << ','
                << srtt / w.peers << ',' << retries << std::endl;
      next_sample = received + 250ms;
    }
    if (received >= end && echoed == accepted)
      break;
    const auto wake = received >= end     ? cutoff
                      : offered < planned ? w.due(start, offered)
                                          : end;
    wait_until_ready(client, wake);
  }
  const auto elapsed = Clock::now() - start;
  const auto cpu = cpu_ms() - cpu_start;
  uint64_t data = 0, retries = 0, expired = 0;
  for (auto peer : peers) {
    const auto info = client.info(peer).value();
    data += info.paths[0].data_packets;
    retries += info.paths[0].retry_packets;
    expired += info.queue.expired;
    client.close(peer);
  }
  if (client.peer_count())
    throw std::runtime_error("client peer cleanup failed");
  std::sort(latencies.begin(), latencies.end());
  std::cout << "planned,offered,skipped,accepted,full,echoed,missing,timely,"
               "min_peer_echoes,data_packets,retry_packets,queue_expired,"
               "connect_ms,elapsed_ms,goodput_mbps,p50_ms,p95_ms,p99_ms,"
               "cpu_ms,peak_rss_kib\n"
            << planned << ',' << offered << ',' << planned - offered << ','
            << accepted << ',' << offered - accepted << ',' << echoed << ','
            << accepted - echoed << ',' << timely << ','
            << *std::min_element(replies.begin(), replies.end()) << ',' << data
            << ',' << retries << ',' << expired << ',' << std::fixed
            << std::setprecision(6) << ms(start - opening) << ',' << ms(elapsed)
            << ',' << 8.0 * echoed * w.bytes / (1000 * ms(elapsed));
  for (int p : {50, 95, 99}) {
    std::cout << ',';
    if (echoed)
      std::cout << latencies[(p * echoed + 99) / 100 - 1];
  }
  std::cout << ',' << cpu << ',' << peak_kib() << '\n';
}
} // namespace

int main(int argc, char **argv) try {
  if (argc != 10)
    throw std::invalid_argument("pulse_load IP PORT PEERS BYTES HZ BURST "
                                "DURATION_MS DEADLINE_MS DRAIN_MS");
  run({argv[1], uint16_t(number(argv[2], 1, 65535))},
      {number(argv[3], 1, 64), number(argv[4], 4, network_max_message),
       number(argv[5], 1, 10000), number(argv[6], 1, 256),
       milliseconds(number(argv[7], 1, 3600000)),
       milliseconds(number(argv[8], 1, 60000)),
       milliseconds(number(argv[9], 1, 60000))});
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}

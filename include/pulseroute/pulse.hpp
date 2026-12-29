#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pulse {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using namespace std::chrono_literals;
constexpr size_t max_payload = 1188;
enum class Kind : uint8_t { data, ack, reliable };
struct Packet {
  uint32_t id;
  std::string data;
  Kind kind = Kind::data;
  bool operator==(const Packet &) const = default;
};
std::string encode(const Packet &);
Packet decode(std::string_view);

// Each endpoint owns one loopback socket with an optional fixed port.
class Endpoint {
  int fd_;

public:
  explicit Endpoint(uint16_t port = 0);
  int native_handle() const { return fd_; }
  std::optional<Packet> try_receive(uint16_t *source = nullptr) const;
  ~Endpoint();
  Endpoint(const Endpoint &) = delete;
  Endpoint &operator=(const Endpoint &) = delete;
  uint16_t port() const;
  void send(uint16_t destination, const Packet &) const;
  std::optional<Packet> receive(std::chrono::milliseconds timeout) const;
};

enum class Policy { fifo, priority, edf, adaptive, wfq, adaptive_v2 };
struct SchedulerOptions {
  // Reserve one in N dispatches for the oldest feasible message after this
  // wait.
  std::chrono::milliseconds max_wait{100};
  unsigned fairness_interval = 16; // Zero disables age-based service.
  bool decay = true;
  bool low_latency = false;     // Enable gap-based recovery in Multipath.
  bool fixed_estimates = false; // Freeze ranking inputs for comparison studies.
};
struct Message {
  Packet packet;
  Time deadline;
  uint8_t priority;
  std::optional<uint32_t> replacement_key{};
  uint32_t stream = 0;
  Time queued_at{};
  double utility = 0;          // Zero uses the priority as the utility weight.
  uint32_t fragment_group = 0; // Contiguous fragments share a nonzero first ID.
};
struct Budget {
  uint32_t bps;
  size_t bytes = 1200;
  double delay_ms = 0;
  double timeout_ratio = 0;
  double rto_ms = 0;
  bool allow_reliable = true;
  bool allow_retry = true;
  double jitter_ms = 0;
};
enum class Admission { accepted, replaced, full, invalid };
struct Stats {
  size_t expired = 0, replaced = 0, rejected = 0;
};
class Queue {
  std::vector<Message> pending_;
  size_t capacity_;
  // Earliest queued deadline, with insertion order as the tie breaker.
  size_t earliest_ = 0;
  friend class Multipath;
  Message take_selected(Policy policy, const Message *chosen);
  void reindex();
  void erase_at(size_t index);
  Stats stats_;
  SchedulerOptions options_;
  unsigned since_fair_ = 0;
  const Message *adaptive_v2(Time now, Budget budget) const;
  // Virtual service already received by each backlogged stream.
  double virtual_time_ = 0;
  struct Service {
    double finish;
    size_t queued = 0;
    bool considered = false;
  };
  // Lazily populated on the first fair-queue lookup.
  mutable std::map<uint32_t, Service> service_;
  void retire(uint32_t stream);
  template <class M> Admission admit(M &&message, Time now);

public:
  void expire(Time);
  explicit Queue(size_t capacity = 256, SchedulerOptions options = {})
      : capacity_(capacity), options_(options) {
    if (options.max_wait < 0ms)
      throw std::invalid_argument("negative fairness wait");
  }
  Admission try_push(const Message &, Time);
  Admission try_push(Message &&, Time);
  bool push(const Message &m, Time now) {
    auto result = try_push(m, now);
    return result == Admission::accepted || result == Admission::replaced;
  }
  bool full() const { return pending_.size() >= capacity_; }
  size_t available() const { return capacity_ - pending_.size(); }
  size_t size() const { return pending_.size(); }
  Time earliest_deadline() const;
  // Call expire(now) first. Mutating the queue invalidates the result.
  const Message *candidate(Policy, Time, const Budget &) const;
  bool fits(const Budget &, Policy = Policy::adaptive) const;
  std::optional<Message> take(Policy, Time, const Budget &);
  std::optional<Message> take(Policy, Time, uint32_t bits_per_second);
  Stats stats() const { return stats_; }
};
} // namespace pulse

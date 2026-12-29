#pragma once
#include "multipath.hpp"
#include "session.hpp"
#include <memory>

namespace pulse {
struct Address {
  std::string ip;
  uint16_t port = 0;
  bool operator==(const Address &) const = default;
};

using PeerId = uint64_t;
struct NetworkOptions {
  bool listen = false;
  bool reconnect = true;
  bool replicate_critical = false;
  size_t max_peers = 64;
  std::chrono::milliseconds idle_timeout{5000};
  std::chrono::milliseconds connect_timeout{10000};
  Policy policy = Policy::adaptive;
  SchedulerOptions scheduler{};
  // A configured interface is mandatory on every socket when selected.
  std::optional<std::string> wireguard{};
  bool predictive = false; // Dual-path ranking and risk-based replication.
};

enum class EventType { connected, message, reconnecting, timed_out, closed };
struct NetworkEvent {
  EventType type;
  PeerId peer;
  Delivery delivery{};
};

struct PathInfo {
  std::optional<Address> remote;
  bool joined = false, up = false;
  unsigned failures = 0, recoveries = 0;
  uint64_t data_packets = 0;
  double srtt_ms = 0;
  double forecast_ms = 0, recent_timeout = 0;
  uint64_t retry_packets = 0; // Subset of data_packets, excluding probes.
};
struct PeerInfo {
  State state;
  unsigned reconnects;
  std::array<PathInfo, 2> paths{};
  RouteStats transport{};
  Stats queue{};
  size_t retained_ranges = 0;
};

constexpr size_t network_fragment = max_payload - 31;
constexpr size_t network_max_message = network_fragment * max_fragments;

// A single-threaded, nonblocking UDP endpoint for trusted networks.
// The optional second socket is a separate route, with its own address family.
class Node {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  explicit Node(Address local, NetworkOptions options = {},
                std::optional<Address> alternate = {});
  ~Node();
  Address local(size_t path = 0) const;
  int native_handle(size_t path = 0) const;
  PeerId connect(Address remote, std::optional<Address> alternate = {});
  Admission send(PeerId peer, std::string_view payload,
                 MessageOptions options = {});
  std::vector<NetworkEvent> poll();
  Time wake();
  size_t peer_count() const;
  std::optional<PeerInfo> info(PeerId peer) const;
  bool drained(PeerId peer) const;
  // Immediately discard local state. Call drained() first to finish reliable
  // work.
  bool close(PeerId peer);
};
} // namespace pulse

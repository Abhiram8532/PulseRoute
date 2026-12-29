#include "network_socket.hpp"
#include <bitset>
#include <cmath>
#include <sys/random.h>
#include <system_error>

namespace pulse {
namespace {
using detail::UdpAddress;
using detail::UdpSocket;
enum class Op : uint8_t { hello = 1, welcome, ready, data, ack, probe, close };
constexpr size_t header_size = 21;
constexpr uint32_t history_size = 4096;

uint64_t nonce() {
  uint64_t value;
  do {
    auto n = getrandom(&value, sizeof(value), 0);
    if (n < 0 && errno == EINTR) {
      value = 0;
      continue;
    }
    if (n != sizeof(value))
      throw std::system_error(n < 0 ? errno : EIO, std::generic_category(),
                              "getrandom");
  } while (!value);
  return value;
}
void put(std::string &s, uint64_t value, int bytes) {
  while (bytes)
    s.push_back(char((value >> (8 * --bytes)) & 255));
}
uint64_t read(std::string_view s, size_t offset, size_t bytes) {
  uint64_t result = 0;
  for (unsigned char c : s.substr(offset, bytes))
    result = (result << 8) | c;
  return result;
}
struct Assembly {
  uint32_t stream;
  Kind kind;
  unsigned count;
  std::bitset<max_fragments> seen;
  std::string payload;
};

struct Peer {
  PeerId id;
  bool outgoing, dual;
  uint64_t client, server;
  std::array<std::optional<UdpAddress>, 2> remote{};
  // Wire route numbers belong to the initiator. An IPv6-only client can
  // join a dual-stack listener's second socket as its own route zero.
  std::array<size_t, 2> socket_index{0, 1};
  std::array<bool, 2> joined{};
  std::array<uint64_t, 2> sent{}, retries{};
  Time started, heard, next_hello;
  std::chrono::milliseconds backoff{100};
  unsigned reconnects = 0;
  uint32_t next = 1, floor = 1;
  std::map<uint32_t, Assembly> ranges;
  Multipath transport;

  Peer(PeerId id, bool outgoing, bool dual, uint64_t client, Time now,
       const NetworkOptions &options)
      : id(id), outgoing(outgoing), dual(dual), client(client),
        server(outgoing ? 0 : nonce()), started(now), heard(now),
        next_hello(now),
        transport(!dual                        ? Routing::primary
                  : options.predictive         ? Routing::predictive
                  : options.replicate_critical ? Routing::redundant
                                               : Routing::adaptive,
                  options.policy, options.scheduler,
                  std::string(header_size, '\0')) {
    transport.set_joined(0, false);
    transport.set_joined(1, false);
  }
  bool open() const { return joined[0] || joined[1]; }
  bool dialing() const {
    return outgoing && (!joined[0] || (dual && !joined[1]));
  }
  uint8_t flags(size_t path) const {
    return (outgoing ? 4 : 0) | (dual ? 2 : 0) | uint8_t(path);
  }
  void header(std::string &out, Op op, size_t path = 0) const {
    out = "PN\1";
    out.push_back(char(op));
    out.push_back(char(flags(path)));
    put(out, client, 8);
    put(out, server, 8);
  }

  Admission submit(std::string_view data, MessageOptions o, Time now) {
    if (!open() || data.empty() || data.size() > network_max_message ||
        !o.priority || o.lifetime <= 0ms || o.lifetime > 1h ||
        !std::isfinite(o.utility) || o.utility < 0)
      return Admission::invalid;
    const auto count = (data.size() + network_fragment - 1) / network_fragment;
    if ((o.replace && count != 1) || count > probe_bit - next)
      return Admission::invalid;
    if (!o.replace && transport.available(now) < count)
      return Admission::full;
    auto first = next;
    Admission result = Admission::accepted;
    for (size_t i = 0; i < count; ++i) {
      auto part = data.substr(i * network_fragment, network_fragment);
      std::string body;
      body.reserve(header_size + 10 + part.size());
      header(body, Op::data);
      put(body, o.stream, 4);
      put(body, first, 4);
      put(body, i, 1);
      put(body, count, 1);
      body.append(part);
      Message msg{
          {next, std::move(body), o.reliable ? Kind::reliable : Kind::data},
          now + o.lifetime,
          o.priority};
      msg.stream = o.stream;
      msg.utility = o.utility;
      if (count > 1)
        msg.fragment_group = first;
      if (o.replace)
        msg.replacement_key = o.stream;
      result = transport.submit(std::move(msg), now);
      if (result == Admission::invalid || result == Admission::full)
        return result;
      ++next;
    }
    return result;
  }

  // Accept duplicates for feedback but never deliver a range twice. Reject
  // a range that overlaps another message, even when fragments arrive out of
  // order.
  bool accept(const detail::PacketView &p, std::optional<Delivery> &delivery) {
    std::string_view body = p.data;
    if (body.size() <= 31)
      return false;
    const uint32_t stream = read(body, 21, 4), first = read(body, 25, 4);
    const unsigned index = uint8_t(body[29]), count = uint8_t(body[30]);
    body.remove_prefix(31);
    if (first < floor || count > max_fragments || index >= count ||
        first > probe_bit - count || p.id != first + index ||
        (index + 1 < count && body.size() != network_fragment))
      return false;

    auto it = ranges.lower_bound(first);
    if (it == ranges.end() || it->first != first) {
      if (it != ranges.end() && first + count > it->first)
        return false;
      if (it != ranges.begin()) {
        const auto &prev = *std::prev(it);
        if (prev.first + prev.second.count > first)
          return false;
      }
      if (first + count > history_size)
        floor = std::max(floor, first + count - history_size);
      while (!ranges.empty() && ranges.begin()->first < floor)
        ranges.erase(ranges.begin());
      it = ranges.emplace_hint(it, first,
                               Assembly{stream, p.kind, count, {}, {}});
    }
    auto &a = it->second;
    if (a.stream != stream || a.kind != p.kind || a.count != count)
      return false;
    if (a.seen.test(index))
      return true;
    a.seen.set(index);
    if (count == 1) {
      delivery = Delivery{stream, std::string(body)};
      return true;
    }
    // All non-final fragments are full sized. Leave space for any missing
    // prefix and fill each hole in place, even if the short tail came first.
    const size_t offset = index * network_fragment;
    if (a.payload.empty())
      a.payload.reserve(count * network_fragment);
    if (a.payload.size() < offset)
      a.payload.resize(offset);
    a.payload.replace(offset, body.size(), body);
    if (a.seen.count() == count)
      delivery = Delivery{stream, std::move(a.payload)};
    return true;
  }
};
} // namespace

struct Node::Impl {
  NetworkOptions options;
  std::array<std::unique_ptr<UdpSocket>, 2> sockets;
  PeerId serial = 0;
  std::map<PeerId, Peer> peers;
  std::vector<Transmission> ready;
  Packet control_packet;
  Impl(Address local, NetworkOptions opts, std::optional<Address> alternate)
      : options(opts) {
    if (opts.predictive && opts.replicate_critical)
      throw std::invalid_argument("select one replication policy");
    if (!opts.max_peers || opts.idle_timeout < 1s || opts.idle_timeout > 24h ||
        opts.connect_timeout < 100ms || opts.connect_timeout > 24h ||
        opts.scheduler.max_wait < 0ms)
      throw std::invalid_argument("invalid network limits");
    sockets[0] = std::make_unique<UdpSocket>(local, opts.wireguard);
    if (alternate)
      sockets[1] = std::make_unique<UdpSocket>(*alternate, opts.wireguard);
  }
  UdpSocket &socket(size_t path) const {
    if (!sockets.at(path))
      throw std::invalid_argument("missing local route");
    return *sockets[path];
  }
  void control(const Peer &p, size_t path, Op op, uint32_t id = 0) {
    control_packet.id = id;
    p.header(control_packet.data, op, path);
    socket(p.socket_index[path]).enqueue(*p.remote[path], control_packet);
  }
  Peer *lookup(uint64_t client) {
    for (auto &[id, p] : peers)
      if (p.client == client)
        return &p;
    return nullptr;
  }
  uint64_t fresh() {
    uint64_t value;
    do
      value = nonce();
    while (lookup(value));
    return value;
  }
  Peer &create(bool outgoing, bool dual, uint64_t client, Time now) {
    auto id = ++serial;
    return peers.try_emplace(id, id, outgoing, dual, client, now, options)
        .first->second;
  }
  void join(Peer &p, size_t path, Time now, std::vector<NetworkEvent> &events) {
    if (!p.open())
      events.push_back({EventType::connected, p.id});
    p.joined[path] = true;
    p.transport.set_joined(path, true);
    p.heard = now;
  }

  void receive(size_t local, const UdpAddress &from,
               const detail::PacketView &packet, Time now,
               std::vector<NetworkEvent> &events) {
    const auto &body = packet.data;
    if (body.size() < header_size || !body.starts_with("PN\1"))
      return;
    const Op op = Op(uint8_t(body[3]));
    const uint8_t flags = uint8_t(body[4]);
    const size_t path = flags & 1;
    const bool dual = flags & 2, initiator = flags & 4;
    const uint64_t client = read(body, 5, 8), server = read(body, 13, 8);
    if (!client || flags > 7 || (path && !dual) ||
        (op != Op::data && body.size() != header_size))
      return;
    const bool simple = packet.id == 0 && packet.kind == Kind::data;
    Peer *p = lookup(client);
    if (op == Op::hello) {
      if (!options.listen || !initiator || !simple)
        return;
      if (!p) {
        if (server || peers.size() >= options.max_peers)
          return;
        p = &create(false, dual, client, now);
      }
      if (p->outgoing || p->dual != dual || (server && p->server != server) ||
          (p->remote[path] &&
           (p->socket_index[path] != local || *p->remote[path] != from)))
        return;
      p->socket_index[path] = local;
      p->remote[path] = from;
      control(*p, path, Op::welcome);
      return;
    }
    if (!p || p->outgoing == initiator || dual != p->dual || !server ||
        p->socket_index[path] != local || !p->remote[path] ||
        *p->remote[path] != from || (p->server && p->server != server))
      return;
    if (op == Op::welcome && p->outgoing && simple) {
      p->server = server;
      control(*p, path, Op::ready);
      join(*p, path, now, events);
      return;
    }
    if (server != p->server)
      return;
    if (op == Op::ready && !p->outgoing && simple) {
      join(*p, path, now, events);
      return;
    }
    if (op == Op::close && simple) {
      if (p->open())
        events.push_back({EventType::closed, p->id});
      peers.erase(p->id);
      return;
    }
    // A valid frame can complete the responder's handshake if READY was lost.
    if (p->outgoing && !p->joined[path])
      return;
    if (op == Op::ack && packet.kind == Kind::data && packet.id &&
        p->joined[path]) {
      p->transport.acknowledge(path, {packet.id, "", Kind::ack}, now);
    } else if (op == Op::probe && packet.kind == Kind::reliable &&
               (packet.id & probe_bit)) {
      join(*p, path, now, events);
      control(*p, path, Op::ack, packet.id);
    } else if (op == Op::data) {
      std::optional<Delivery> delivered;
      if (!p->accept(packet, delivered))
        return;
      join(*p, path, now, events);
      if (packet.kind == Kind::reliable)
        control(*p, path, Op::ack, packet.id);
      if (delivered)
        events.push_back({EventType::message, p->id, std::move(*delivered)});
    } else
      return;
    p->heard = now;
  }
  Time expiry(const Peer &p) const {
    return p.open() ? p.heard + options.idle_timeout
                    : p.started + options.connect_timeout;
  }
  void service(Peer &p, Time now) {
    if (p.dialing() && now >= p.next_hello) {
      for (size_t i = 0; i < 2; ++i)
        if (p.remote[i] && !p.joined[i])
          control(p, i, Op::hello);
      p.next_hello = now + p.backoff;
      p.backoff = std::min(1000ms, 2 * p.backoff);
    }
    if (!p.open())
      return;
    p.transport.poll_into(now, ready);
    for (auto &tx : ready) {
      if (tx.reason == Reason::probe)
        p.header(tx.packet.data, Op::probe, tx.path);
      else {
        tx.packet.data[4] = char(p.flags(tx.path));
        ++p.sent[tx.path];
        if (tx.reason == Reason::retry)
          ++p.retries[tx.path];
      }
      socket(p.socket_index[tx.path]).enqueue(*p.remote[tx.path], tx.packet);
    }
  }
  void flush() {
    for (auto &s : sockets)
      if (s)
        s->flush();
  }
  std::vector<NetworkEvent> poll() {
    std::vector<NetworkEvent> events;
    for (size_t i = 0; i < 2 && sockets[i]; ++i) {
      auto &input = socket(i);
      unsigned remaining = 64;
      while (remaining) {
        const auto count = input.receive_batch(remaining);
        if (!count)
          break;
        remaining -= count;
        for (unsigned slot = 0; slot < count; ++slot) {
          detail::PacketView packet;
          try {
            packet = input.packet(slot);
          } catch (const std::invalid_argument &) {
            continue; // A malformed datagram still consumes its read budget.
          }
          receive(i, input.source(slot), packet, Clock::now(), events);
        }
        if (count < UdpSocket::slots)
          break;
      }
    }
    const auto now = Clock::now();
    for (auto it = peers.begin(); it != peers.end();) {
      auto &p = it->second;
      if (now >= expiry(p)) {
        if (p.outgoing && p.open() && options.reconnect) {
          Peer next(p.id, true, p.dual, fresh(), now, options);
          next.remote = p.remote;
          next.socket_index = p.socket_index;
          next.reconnects = p.reconnects + 1;
          p = std::move(next);
          events.push_back({EventType::reconnecting, p.id});
        } else {
          if (p.open() || p.outgoing)
            events.push_back({EventType::timed_out, p.id});
          it = peers.erase(it);
          continue;
        }
      }
      service(p, now);
      ++it;
    }
    flush();
    return events;
  }
};

Node::Node(Address local, NetworkOptions opts, std::optional<Address> alternate)
    : impl_(std::make_unique<Impl>(local, opts, alternate)) {}
Node::~Node() = default;
Address Node::local(size_t path) const { return impl_->socket(path).local(); }
int Node::native_handle(size_t path) const { return impl_->socket(path).fd(); }
PeerId Node::connect(Address remote, std::optional<Address> alternate) {
  if (impl_->peers.size() >= impl_->options.max_peers)
    throw std::length_error("peer limit reached");
  std::array<std::optional<UdpAddress>, 2> targets;
  size_t local = 0;
  if (!alternate && impl_->sockets[1] &&
      impl_->socket(0).family() != UdpAddress(remote).address.ss_family)
    local = 1;
  targets[0] = impl_->socket(local).destination(remote);
  if (alternate)
    targets[1] = impl_->socket(1).destination(*alternate);
  auto &p =
      impl_->create(true, alternate.has_value(), impl_->fresh(), Clock::now());
  p.socket_index[0] = local;
  p.remote = targets;
  return p.id;
}
Admission Node::send(PeerId peer, std::string_view payload,
                     MessageOptions options) {
  auto it = impl_->peers.find(peer);
  if (it == impl_->peers.end())
    return Admission::invalid;
  return it->second.submit(payload, options, Clock::now());
}
std::vector<NetworkEvent> Node::poll() { return impl_->poll(); }
Time Node::wake() {
  Time result = Time::max();
  const auto now = Clock::now();
  for (auto &[id, p] : impl_->peers) {
    result = std::min(result, impl_->expiry(p));
    if (p.dialing())
      result = std::min(result, p.next_hello);
    if (p.open())
      result = std::min(result, p.transport.wake(now));
  }
  return result;
}
size_t Node::peer_count() const { return impl_->peers.size(); }
std::optional<PeerInfo> Node::info(PeerId peer) const {
  auto it = impl_->peers.find(peer);
  if (it == impl_->peers.end())
    return {};
  auto &p = it->second;
  PeerInfo result{p.open() ? State::open : State::opening, p.reconnects};
  for (size_t i = 0; i < 2; ++i) {
    auto &path = result.paths[i];
    auto &route = p.transport.route(i);
    if (p.remote[i])
      path.remote = p.remote[i]->display();
    path.joined = p.joined[i];
    path.up = path.joined && route.up;
    path.failures = route.failures;
    path.recoveries = route.recoveries;
    path.data_packets = p.sent[i];
    path.retry_packets = p.retries[i];
    path.srtt_ms = route.window.monitor().srtt_ms();
    path.forecast_ms = route.window.monitor().forecast_ms();
    path.recent_timeout = route.window.monitor().recent_timeout();
  }
  result.transport = p.transport.stats();
  result.queue = p.transport.queue().stats();
  result.retained_ranges = p.ranges.size();
  return result;
}
bool Node::drained(PeerId peer) const {
  auto it = impl_->peers.find(peer);
  return it != impl_->peers.end() && it->second.open() &&
         it->second.transport.drained();
}
bool Node::close(PeerId peer) {
  auto it = impl_->peers.find(peer);
  if (it == impl_->peers.end())
    return false;
  auto &p = it->second;
  for (size_t i = 0; i < 2; ++i)
    if (p.joined[i])
      impl_->control(p, i, Op::close);
  impl_->flush();
  impl_->peers.erase(it);
  return true;
}
} // namespace pulse

#include "pulseroute/network.hpp"
#include <iostream>
#include <set>
#include <thread>
using namespace pulse;
namespace {
const Address v4{"127.0.0.1", 0}, v6{"::1", 0};
constexpr NetworkOptions listener{.listen = true};
void check(bool ok, std::string_view what) {
  if (!ok)
    throw std::runtime_error(std::string(what));
}
template <class F> void until(F tick, std::chrono::seconds timeout = 5s) {
  const auto end = Clock::now() + timeout;
  do {
    if (tick())
      return;
    std::this_thread::sleep_for(100us);
  } while (Clock::now() < end);
  throw std::runtime_error("progress timeout");
}
PeerId open(Node &client, Node &server, PeerId id, bool dual = false) {
  PeerId incoming = 0;
  until([&] {
    client.poll();
    for (auto &e : server.poll())
      if (e.type == EventType::connected)
        incoming = e.peer;
    return incoming && client.info(id)->state == State::open &&
           (!dual || (client.info(id)->paths[1].joined &&
                      server.info(incoming)->paths[1].joined));
  });
  return incoming;
}
void duplex() {
  Node server(v4, listener), client(v4, {.policy = Policy::adaptive_v2});
  auto id = client.connect(server.local());
  check(client.send(id, "early") == Admission::invalid, "pre-handshake");
  auto remote = open(client, server, id);
  std::string data(network_max_message, 'x');
  data[31] = '\0';
  check(client.send(id, data + "x") == Admission::invalid, "max size");
  check(client.send(id, data, {.replace = true}) == Admission::invalid,
        "fragment replacement");
  check(client.send(id, data, {.stream = 7, .lifetime = 4s}) ==
            Admission::accepted,
        "fragment");
  check(client.send(id, "old", {.stream = 5, .replace = true}) ==
            Admission::accepted,
        "admit");
  check(client.send(id, "new", {.stream = 5, .replace = true}) ==
            Admission::replaced,
        "replace");
  check(client.send(id, data) == Admission::full, "atomic capacity");
  check(server.send(remote, "push", {.stream = 2, .reliable = false}) ==
            Admission::accepted,
        "push");
  std::set<uint32_t> delivered;
  until([&] {
    for (auto &e : client.poll()) {
      check(e.peer == id && e.delivery.payload == "push" &&
                e.delivery.stream == 2,
            "server push");
      check(delivered.insert(2).second, "duplicate push");
    }
    for (auto &e : server.poll()) {
      check(e.type == EventType::message && e.peer == remote, "inbound peer");
      const auto &msg = e.delivery;
      check((msg.stream == 7 && msg.payload == data) ||
                (msg.stream == 5 && msg.payload == "new"),
            "contents");
      check(delivered.insert(msg.stream).second, "duplicate delivery");
    }
    return delivered.size() == 3 && client.drained(id);
  });
  check(client.info(id)->transport.confirmed == 65 &&
            client.info(id)->queue.replaced == 1,
        "feedback counts");
  check(client.close(id) && !client.close(id) && !client.info(id),
        "local release");
  until([&] {
    for (auto &e : server.poll())
      if (e.type == EventType::closed && e.peer == remote)
        return true;
    return false;
  });
  check(!server.peer_count() && server.wake() == Time::max(), "remote release");
}
void mixed_stack() {
  Node server(v4, listener, v6), client(v4, {}, v6);
  auto ipv4 = client.connect(server.local());
  auto ipv6 = client.connect(server.local(1));
  std::set<PeerId> replies;
  until([&] {
    for (auto &e : client.poll()) {
      if (e.type == EventType::connected)
        check(client.send(e.peer, e.peer == ipv4 ? "v4" : "v6") ==
                  Admission::accepted,
              "mixed submit");
      else {
        check(e.type == EventType::message &&
                  e.delivery.payload == (e.peer == ipv4 ? "v4" : "v6"),
              "mixed reply");
        replies.insert(e.peer);
      }
    }
    for (auto &e : server.poll())
      if (e.type == EventType::message) {
        auto address = server.info(e.peer)->paths[0].remote.value();
        check((address == client.local() && e.delivery.payload == "v4") ||
                  (address == client.local(1) && e.delivery.payload == "v6"),
              "mixed peer");
        check(server.send(e.peer, e.delivery.payload) == Admission::accepted,
              "mixed response");
      }
    return replies.contains(ipv4) && replies.contains(ipv6);
  });
  check(server.peer_count() == 2, "mixed peers");
}
void long_session() {
  Node server(v4, listener), client(v4);
  auto id = client.connect(server.local());
  auto rx = open(client, server, id);
  constexpr size_t total = 4352;
  size_t sent = 0;
  std::set<unsigned> received;
  until(
      [&] {
        client.poll();
        while (sent < total && sent - received.size() < 64) {
          auto status = client.send(id, std::to_string(sent), {.lifetime = 5s});
          check(status == Admission::accepted, "long admission");
          ++sent;
        }
        for (auto &e : server.poll()) {
          auto index = std::stoul(e.delivery.payload);
          check(index < sent && received.insert(index).second, "long delivery");
        }
        return received.size() == total && client.drained(id);
      },
      20s);
  check(server.info(rx)->retained_ranges == 4096 &&
            !client.info(id)->reconnects,
        "bounded history");
}
void reconnect() {
  Node client(v4, {.idle_timeout = 1s, .connect_timeout = 3s});
  auto server = std::make_unique<Node>(v4, listener);
  auto addr = server->local();
  auto id = client.connect(addr);
  open(client, *server, id);
  server.reset();
  check(client.send(id, "old", {.lifetime = 5s}) == Admission::accepted,
        "old send");
  bool reconnecting = false, connected = false;
  until([&] {
    for (auto &e : client.poll()) {
      check(e.peer == id, "handle changed");
      if (e.type == EventType::reconnecting) {
        reconnecting = true;
        check(client.send(id, "early") == Admission::invalid,
              "reconnecting admission");
        server = std::make_unique<Node>(addr, listener);
      }
      if (e.type == EventType::connected) {
        connected = true;
        check(client.send(id, "fresh") == Admission::accepted, "new send");
      }
    }
    if (server)
      for (auto &e : server->poll())
        if (e.type == EventType::message) {
          check(e.delivery.payload == "fresh", "stale work replayed");
          return true;
        }
    return false;
  });
  check(reconnecting && connected && client.info(id)->reconnects == 1,
        "reconnection events");
}
void cleanup() {
  Node server(v4, {.listen = true,
                   .max_peers = 1,
                   .idle_timeout = 1s,
                   .connect_timeout = 500ms});
  Node client(v4, {.max_peers = 1, .connect_timeout = 500ms});
  auto id = client.connect(server.local());
  auto rx = open(client, server, id);
  bool full = false;
  try {
    client.connect(server.local());
  } catch (const std::length_error &) {
    full = true;
  }
  check(full, "outbound cap");
  Node second(v4, {.connect_timeout = 300ms});
  auto other = second.connect(server.local());
  bool expired = false;
  until([&] {
    for (auto &e : second.poll())
      expired |= e.type == EventType::timed_out && e.peer == other;
    for (auto &e : server.poll())
      if (e.type == EventType::timed_out && e.peer == rx)
        return true;
    return false;
  });
  check(expired && !second.peer_count() && !server.peer_count(),
        "idle or incomplete cleanup");
  open(second, server, second.connect(server.local()));
}
void paths() {
  Node server(v4, listener, v6), client(v4, {.replicate_critical = true}, v6);
  auto id = client.connect(server.local(), server.local(1));
  auto peer = open(client, server, id, true);
  until([&] {
    server.poll();
    client.poll();
    auto info = client.info(id).value();
    return info.paths[0].srtt_ms > 0 && info.paths[1].srtt_ms > 0;
  });
  check(client.send(id, "critical", {.priority = 100, .lifetime = 2s}) ==
            Admission::accepted,
        "replicated admission");
  unsigned count = 0;
  until([&] {
    client.poll();
    for (auto &e : server.poll())
      if (e.type == EventType::message)
        ++count;
    return client.drained(id);
  });
  auto info = client.info(id).value();
  check(count == 1 && info.transport.replicas == 1 &&
            server.info(peer)->retained_ranges == 1,
        "duplicate suppression");
  check(info.paths[0].data_packets && info.paths[1].data_packets,
        "path counts");
}
void failover() {
  // Route A is a controllable IPv4 relay. Route B uses native IPv6.
  Endpoint relay;
  Node server(v4, listener, v6), client(v4, {}, v6);
  auto id = client.connect({"127.0.0.1", relay.port()}, server.local(1));
  bool drop = false, delivered = false;
  auto tick = [&] {
    client.poll();
    for (auto &e : server.poll())
      if (e.type == EventType::message) {
        check(!delivered && e.delivery.payload == "survivor",
              "failover delivery");
        delivered = true;
      }
    uint16_t source;
    while (auto packet = relay.try_receive(&source))
      if (!drop)
        relay.send(source == client.local().port ? server.local().port
                                                 : client.local().port,
                   *packet);
  };
  until([&] {
    tick();
    auto paths = client.info(id)->paths;
    return paths[0].srtt_ms > 0 && paths[1].srtt_ms > 0;
  });
  drop = true;
  until([&] {
    tick();
    return client.info(id)->paths[0].failures != 0;
  });
  check(client.send(id, "survivor") == Admission::accepted,
        "failover admission");
  until([&] {
    tick();
    return delivered && client.drained(id);
  });
  check(client.info(id)->paths[1].data_packets > 0, "path B unused");
  drop = false;
  until([&] {
    tick();
    return client.info(id)->paths[0].recoveries != 0;
  });
  check(!client.info(id)->reconnects, "failover replaced session");
}
void validation() {
  Node node(v4);
  for (Address address :
       {Address{"bad", 42}, Address{"::1", 42}, v4, Address{"0.0.0.0", 22}}) {
    bool failed = false;
    try {
      node.connect(address);
    } catch (const std::invalid_argument &) {
      failed = true;
    }
    check(failed, "invalid destination");
  }
  check(!node.peer_count(), "failed connect consumed slot");
  Node server(v4, listener);
  Endpoint sender;
  std::string hello("PN\1\1\4", 5);
  hello += std::string(8, 'a') + std::string(8, '\0');
  sender.send(server.local().port, {0, hello});
  check(server.poll().empty() && server.peer_count() == 1, "half-open");
  auto response = sender.receive(200ms).value();
  auto ready = response.data;
  ready[3] = 3;
  ready[4] = 4;
  Endpoint stranger;
  stranger.send(server.local().port, {0, ready});
  ready.back() ^= 1;
  sender.send(server.local().port, {0, ready});
  check(server.poll().empty(), "wrong peer or session");
  ready.back() ^= 1;
  sender.send(server.local().port, {0, ready});
  auto events = server.poll();
  check(events.size() == 1 && events.front().type == EventType::connected,
        "valid ready");
  ready[3] = 4;
  sender.send(server.local().port,
              {1, ready + std::string(12, '\0'), Kind::reliable});
  check(server.poll().empty() &&
            !server.info(events.front().peer)->retained_ranges,
        "invalid fragments");

  // A short tail arrives before a full prefix, followed by duplicates on
  // both sides of delivery. Each fragment must retain its original offset.
  ready.append(7, '\0'); // Stream 0 and the first three bytes of ID 1.
  ready.push_back(1);
  auto fragment = [&](unsigned index, const std::string &bytes) {
    auto body = ready;
    body.push_back(char(index));
    body.push_back(3);
    sender.send(server.local().port, {1 + index, body + bytes, Kind::reliable});
  };
  const std::string first(network_fragment, 'a'), second(network_fragment, 'b');
  fragment(2, "end");
  fragment(2, "duplicate");
  fragment(0, first);
  check(server.poll().empty(), "premature delivery");
  fragment(1, second);
  fragment(2, "duplicate");
  events = server.poll();
  check(events.size() == 1 && events[0].type == EventType::message &&
            events[0].delivery.payload == first + second + "end",
        "reordered fragments");
}
} // namespace
int main(int argc, char **argv) try {
  if (argc != 2)
    return 2;
  std::string_view name = argv[1];
  if (name == "duplex")
    duplex();
  else if (name == "mixed_stack")
    mixed_stack();
  else if (name == "long_session")
    long_session();
  else if (name == "reconnect")
    reconnect();
  else if (name == "cleanup")
    cleanup();
  else if (name == "paths")
    paths();
  else if (name == "failover")
    failover();
  else if (name == "validation")
    validation();
  else
    return 2;
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}

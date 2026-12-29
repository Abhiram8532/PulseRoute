# Network sessions

Use [`pulse::Node`](../include/pulseroute/network.hpp) for two-way UDP messaging between Linux processes. A node owns one or two nonblocking sockets. It can initiate connections, accept clients when configured to listen, or do both. Each peer has its own queue, retransmission state, path measurements and receive history.

**Use a trusted network or [require WireGuard](SECURITY.md).** The base protocol carries plaintext. Address checks and session identifiers help reject unrelated or delayed datagrams. They do not authenticate a peer or prevent on-path manipulation. Keep the example server off the public Internet.

## Try an exchange

Build the tool from the repository root on Linux or Ubuntu under WSL 2.

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release --target pulse_node
```

Run the server in one terminal. Port zero selects a free port. A fixed port is convenient for a second machine.

```bash
./build/release/pulse_node serve 127.0.0.1 9000
```

In another terminal, send a request and check the echoed response.

```bash
./build/release/pulse_node request 127.0.0.1 9000 "vehicle 7 online"
```

The server prints `READY 9000` and serves concurrent requests until interrupted. The client checks both the stream and the returned bytes before printing `vehicle 7 online`. It exits with a nonzero status on failure. Both commands use Adaptive Scheduler 2.0. For IPv6 use `::1` in both commands.

For two computers, build the tool on both, bind the server to its reachable LAN address, then use that address on the client. The network must route UDP to the chosen port. In WSL 2 the default NAT network can prevent incoming LAN traffic. A mirrored WSL network with an appropriate Windows and Hyper-V firewall rule, or a directly reachable Linux host, can receive the connection. A Windows TCP port proxy cannot carry UDP. Bind only to the intended interface.

## Embed the library

Link [`PulseRoute::pulseroute`](CLIENT.md#cmake-integration). Use one event loop per node and serialize access. Here is a listener that accepts IPv4 and IPv6 peers concurrently.

```cpp
#include <pulseroute/network.hpp>

pulse::Node listener({"127.0.0.1", 9000},
                     {.listen = true, .max_peers = 32},
                     pulse::Address{"::1", 9000});
```

A client may connect over either family. For a two-path connection, supply two local bindings and two destinations belonging to the same listener. Replace loopback literals with addresses on separate links to test route diversity.

```cpp
pulse::Node peer({"127.0.0.1", 0},
                 {.replicate_critical = true,
                  .policy = pulse::Policy::adaptive_v2},
                 pulse::Address{"::1", 0});
auto id = peer.connect({"127.0.0.1", 9000}, pulse::Address{"::1", 9000});
```

A single remote address selects a matching local family. With two destinations, their order matches the client's local bindings. Each side learns a return route on the receiving socket. The first joined route opens the session. The other route can join later. Listening defaults to off. Addresses are numeric IPv4 or unscoped IPv6 literals. Use concrete unicast destinations and nonzero remote ports.

### Event loop

`connect()` returns a local handle immediately. Call `poll()` to start the handshake, then submit messages on the connected event. A server can use its own handle to send data at any time while connected, including before the first client message.

```cpp
for (const auto &event : peer.poll()) {
    if (event.peer == id && event.type == pulse::EventType::connected) {
        auto result = peer.send(id, "ready", {.stream = 7, .priority = 95});
        if (result == pulse::Admission::full) {
            // Retain the payload and try again after progress.
        }
    }
}
```

Poll repeatedly. Watch each `native_handle(i)` for readability and use the absolute steady-clock deadline from `wake()` to arm a timer. Recompute it after sending or connecting. A single call reads at most 64 datagrams per socket and services every peer. A due timer means poll again. See [the echo tool](../apps/node.cpp) for a complete single-socket loop.

| Event | Meaning |
|---|---|
| `connected` | First route established. A new connection after recovery also emits this event. |
| `message` | `delivery.stream` and `delivery.payload` contain one complete message. |
| `reconnecting` | The initiator detected inactivity. The local handle survives, and the old transport state is discarded. |
| `timed_out` | Opening or recovery expired, or an established session expired without recovery. The handle is gone. |
| `closed` | A remote close arrived. The handle is gone. |

`send()` copies admitted bytes. It returns `accepted`, `replaced`, `full` or `invalid` using the same [message options](CLIENT.md#message-options) as the loopback client. A queue accepts a fragmented payload as one batch. Stream replacement applies only to an unsent single fragment. Arrival order may differ from submission order.

### UDP batching

Each socket has 16 transmit slots and 16 receive slots shared by all peers. The slots reserve 38,400 bytes of wire storage per socket, plus addresses and descriptors. A poll reads up to 64 datagrams per socket with nonblocking `recvmmsg`. Truncated or malformed frames count toward that limit. The decoder borrows the receive slot during processing. A fragmented message uses one contiguous buffer and a 64-bit receipt mask. Fragments fill their final offsets even if the last fragment arrives first. Delivered events own their payloads.

The transport applies pacing and congestion limits before batching. A full transmit batch, the end of `poll()` or a local close flushes ready datagrams with `sendmmsg`. A lone message never waits for another message to fill a batch. A partial write advances past the sent prefix. An interrupted call retries the same prefix. A transient socket failure counts as a lost attempt for the first unsent packet, and the socket proceeds to the next destination. Reliable packets retain their normal retry timers.

### Limits and recovery

| Resource | Behavior |
|---|---|
| Peer table | 64 peers by default, including pending handshakes. Local overflow throws `std::length_error`. Excess incoming handshakes are ignored. |
| Per-peer queue | 128 datagrams. Each application message spans 1–64 fragments of up to 1,157 bytes each, or 74,048 bytes total. |
| History | A sliding 4,096-packet window per direction. Older ranges, including incomplete ones, are discarded. A delayed packet below the window is ignored. |
| Packet IDs | Each direction uses IDs 1 through 2,147,483,647 per session, including queued replacements. A batch crossing the limit returns `invalid`. Start a fresh connection before exhaustion. |
| Timers | The opening and recovery attempt each default to 10 seconds. HELLO retries back off from 100 ms to one second. The established idle timeout defaults to five seconds. Path probes keep healthy idle sessions alive. |
| Reconnect | Enabled on the initiator by default. A new handshake gets fresh identifiers. The listener assigns its own new handle. Pending data is never automatically replayed across sessions. |

Use `info(id)` to inspect current path addresses, join status, RTT, failure and recovery counters, queue statistics and transport outcomes. Each path reports `data_packets` and its `retry_packets` subset. These count dispatch attempts, exclude probes and reset with the session. Rebuild C++ consumers after the addition of this field. The [load driver](../benchmarks/STRESS.md) exercises the same API across processes and hosts. Route selection uses [Multipath](../benchmarks/MULTIPATH.md) with the configured queue policy. Optional replication requires priority at least 80, a reliable payload of at most 225 application bytes and sufficient time and credit on the alternate path. Each copy is acknowledged on its own path. Both share the same reassembly and duplicate history.

`drained(id)` means no queued or pending reliable work remains. Expired and exhausted messages also leave the transport. Application-level success requires an application reply. `close(id)` immediately discards local state and sends a best-effort close on each joined path. A missed close is handled by inactivity timers. Destroying a node closes its sockets. A lost session does not guarantee exactly-once application behavior across reconnects.

## Recovery and route selection

The network CLIs enable `NetworkOptions{.scheduler = {.low_latency = true}}`. The library default preserves timeout-only recovery. Once an RTT sample is available, low-latency mode gives first transmissions a timeout of at least smoothed RTT plus the larger of 10 ms and twice the jitter estimate, capped at the maximum RTO. This protects a stable connection against short scheduling stalls. Probes, retries and explicit timer overrides keep their existing timers.

When three distinct later first transmissions on the same path have been acknowledged, the window shortens the missing packet’s timer. It waits at least the larger of 5 ms, 1.125 times smoothed RTT and smoothed RTT plus twice the jitter estimate from the original send. It never extends the original timeout. Reordering can still cause an unnecessary retry. Ordinary pacing, expiry and congestion reduction rules apply.

Enable `.predictive = true` for [forecast-based path selection](../benchmarks/MULTIPATH.md#predictive-routing-experiment). This dual-path mode also makes extra copies of critical packets conditional on primary risk. Leave `.replicate_critical` off when selecting it. Inspect `forecast_ms` and `recent_timeout` on each PathInfo.

## Verification

Build all test targets and run the networking subset with

```bash
cmake --build build/release
ctest --test-dir build/release -R '^(network|batch)_' --output-on-failure
```

[Batch tests](../tests/batch.cpp) exercise multiple destinations, short sends, interruptions, transient loss, malformed frames and slot reuse. [Lifecycle tests](../tests/network.cpp) check full-size binary delivery, backpressure, concurrent address families, a 4,352-message session, restart recovery, resource cleanup, wrong-source rejection, replication and failover through a controlled UDP relay. [Process tests](../tests/network.py) launch three concurrent clients. Main-branch CI also runs both address families across [two Linux network namespaces](../tests/netem.py) connected by a rate-limited virtual Ethernet pair. This emulates separate network stacks on one kernel.

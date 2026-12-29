# Encrypted network sessions

PulseRoute can require a **Linux kernel WireGuard interface** for a Node. WireGuard handles mutual public-key authentication, encryption, key rotation and replay protection between hosts. The host administrator owns the keys, routing and peer configuration. PulseRoute never reads private keys or implements its own cryptography.

Use an existing WireGuard deployment or follow the [official quick start](https://www.wireguard.com/quickstart/). Verify peer public keys over an independent trusted channel. Assign each peer a distinct tunnel address and restrict its AllowedIPs to its assigned address (for example a /32). Restrict the server firewall to the intended tunnel and peers. Use the tunnel IP for both commands. Example for a server whose wg0 address is 10.44.0.1 and a second machine with wg0 at 10.44.0.2.

```bash
# Server
PULSE_WIREGUARD=wg0 build/release/pulse_node serve 10.44.0.1 9000
# Client
PULSE_WIREGUARD=wg0 build/release/pulse_node request 10.44.0.1 9000 hello
PULSE_WIREGUARD=wg0 python3 benchmarks/stress.py --remote 10.44.0.1 9000
```

In C++, select the device explicitly on **both** endpoints. The environment variable applies only to the two CLI tools.

```cpp
pulse::Node server({"10.44.0.1", 9000}, {.listen = true, .wireguard = "wg0"});
pulse::Node client({"10.44.0.2", 0}, {.wireguard = "wg0"});
auto peer = client.connect(server.local());
```

Before binding the UDP address, every socket binds to the selected device with SO_BINDTODEVICE. PulseRoute queries the bound interface index and verifies its link kind through rtnetlink. Missing, empty and non-WireGuard devices fail startup. There is no retry over a plaintext socket. The same constraint applies to both paths. Linux must support these socket options and the calling account must have permission to bind the device.

The default remains ordinary UDP for isolated experiments. Without a tunnel the protocol has no secrecy or peer authentication. The loopback examples, benchmark simulations and packet CLI do not apply this option. WireGuard authenticates hosts, not individual applications or users. The local host, destination and any forwarding gateway can access plaintext. Avoid forwarding, broad AllowedIPs and untrusted local processes. A tunnel does not provide application authorization or protection from malicious authenticated peers. Use a current, patched kernel.

The main-branch test creates ephemeral peer keys in two temporary namespaces, exercises concurrent echoes including a fragmented message and verifies both handshake timestamps. Local tests check that requesting an invalid device fails before the server announces readiness.

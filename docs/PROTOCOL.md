# PulseRoute datagram protocol v1

The repository version and the wire version are independent. One IPv4 UDP datagram carries exactly one frame. All multibyte fields use big-endian byte order. The maximum frame length is 1,200 bytes including the header. The base header carries no fragmentation fields. The optional session envelope described below uses payload bytes for reassembly metadata.

| Offset | Bytes | Field | Accepted values |
|---:|---:|---|---|
| 0 | 4 | Magic | ASCII `PRTE` |
| 4 | 1 | Wire version | 1 |
| 5 | 1 | Kind | 0 best effort, 1 acknowledgment, 2 reliable |
| 6 | 4 | Message ID | Unsigned 32-bit integer |
| 10 | 2 | Payload length | Exact number of bytes following the header |
| 12 | 0–1,188 | Payload | Empty for ACKs, nonempty for both data kinds |

Payloads may contain zero bytes. The [codec](../src/transport.cpp) rejects mismatched lengths, unknown kinds or versions, invalid magic and invalid sizes. The receiver skips malformed datagrams. Deadlines, priorities and replacement keys stay on the sender. An ACK confirms reception of an ID and carries no application processing or arrival time information.

## Example exchange

The first line encodes a reliable message with ID 4 and payload `brake`. The second line acknowledges it.

```text
50 52 54 45 01 02 00 00 00 04 00 05 62 72 61 6b 65
50 52 54 45 01 01 00 00 00 04 00 00
```

```mermaid
sequenceDiagram
    participant S as Sender
    participant R as Receiver
    participant A as Application
    S->>R: Reliable ID 4
    R--xS: ACK 4 lost
    R->>A: Deliver ID 4 once
    Note over S: Timeout, credit available, deadline still open
    S->>R: Retry ID 4
    R-->>S: ACK 4
    Note over R: Suppress duplicate
    Note over S: Confirm without taking an RTT sample
```

The default command-line sender allows three retries, starting with a 200 ms timeout. It accepts feedback only from its configured loopback peer. An ACK before the deadline can still resolve a message while its retry waits for credit. A message expires at the sender when the clock reaches its deadline. The benchmark separately counts first arrival exactly at the deadline as timely. A lost or late ACK can therefore leave a timely delivery unconfirmed.

## Session rules

- Assign a unique ID to each new message and reuse that ID on retries. The single-path receiver deduplicates reliable messages by source port and ID. It accepts repeated reliable copies during its grace period to resend ACKs. Best-effort data receives no ACK.
- Multipath reserves the high bit of the ID for probes. Both paths share one application ID space and receiver history. Reliable probes carry a single question mark byte, receive an ACK on their path and never reach the consumer. Each reliable replica receives its own ACK on the ingress path.
- Duplicate history ends with the session. A restart loses that history. There is no negotiation, authentication, encryption or durable exactly-once delivery. Use trusted, isolated experiments.

[Protocol and queue checks](../tests/checks.cpp) exercise encoding, malformed frames and deadline boundaries. [Loss tests](../tests/loss.py) use a UDP relay to drop data or acknowledgments.

## Session envelope

The [C++ client](CLIENT.md) uses an optional payload format above the base frame. Both endpoints must use the session API. The packet-level CLI treats payloads as opaque bytes. All offsets below start at the first payload byte. Integers use network byte order.

| Offset | Bytes | Field |
|---:|---:|---|
| 0 | 2 | ASCII `PS` |
| 2 | 1 | Envelope version 1 |
| 3 | 1 | OPEN 1, DATA 2, CLOSE 3 or PROBE 4 |
| 4 | 4 | Session identifier S |
| 8 | 4 | Stream ID, DATA only |
| 12 | 4 | First packet ID of the message, DATA only |
| 16 | 2 | Zero-based fragment index, DATA only |
| 18 | 2 | Fragment count from 1 to 64, DATA only |
| 20 | variable | DATA bytes, up to 1,168 per fragment |

OPEN and CLOSE are reliable eight-byte payloads with packet IDs S and S + 4,097. The client chooses S with its high bit and low 13 bits clear. A receiver binds to one source port and session. Repeated OPEN during the active session and repeated CLOSE after shutdown receive another ACK. ACKs retain the base frame's zero-length payload.

PROBE is an optional reliable eight-byte envelope on an open session. Its packet ID has the high bit set and a separate ascending sequence in the low 31 bits. A matching receiver acknowledges the probe without creating an assembly or delivering data. Older receivers ignore it. A probe is never retransmitted and consumes no application packet ID.

DATA occupies disjoint contiguous ranges between S + 1 and S + 4,096. The outer packet ID must equal the first ID plus the fragment index. All nonfinal fragments are full. The receiver checks range, index, stream, count and reliability consistency before accepting fragments in any order. Reliable duplicates are acknowledged again. A complete range is emitted once. A missing fragment prevents partial delivery. CLOSE discards incomplete messages. Session identifiers provide correlation only and offer no authentication.

## Network envelope

[`Node`](NETWORK.md) peers use a separate `PN` envelope over the same 12-byte PRTE frame. The maximum wire size remains 1,200 bytes. All multibyte integers are in network byte order.

| Payload offset | Bytes | Meaning |
|---:|---:|---|
| 0 | 2 | ASCII `PN` |
| 2 | 1 | Envelope version 1 |
| 3 | 1 | HELLO 1, WELCOME 2, READY 3, DATA 4, ACK 5, PROBE 6, CLOSE 7 |
| 4 | 1 | Bit 0 selects the route, bit 1 indicates two routes, bit 2 indicates the initiator sent the frame. Remaining bits must be zero. |
| 5 | 8 | Nonzero initiator identifier |
| 13 | 8 | Responder identifier. Zero only during initial HELLO. |
| 21 | 4 | DATA stream |
| 25 | 4 | First packet ID in the DATA range |
| 29 | 1 | Zero-based fragment index |
| 30 | 1 | Fragment count, 1–64 |
| 31 | variable | Up to 1,157 application bytes. Nonfinal fragments must be full. |

Control envelopes are exactly 21 bytes. HELLO, WELCOME, READY and CLOSE use PRTE kind data and ID zero. PROBE uses reliable kind and a high-bit ID. A network ACK uses PRTE kind data with the acknowledged ID and the full session envelope. This distinguishes delayed ACKs across restarts and isolates both directions. DATA uses the data or reliable kind and an ID equal to the first ID plus fragment index.

```mermaid
sequenceDiagram
    participant A as Initiator
    participant B as Listener
    A->>B: HELLO (C, 0)
    B->>A: WELCOME (C, S)
    A->>B: READY (C, S)
    A->>B: Reliable DATA 1
    B->>A: ACK 1
    B->>A: Reliable DATA 1
    A->>B: ACK 1
```

The initiator generates C and the listener generates S. Repeated HELLO frames reuse the half-open session. On each route the receiver checks the source address, port, local socket, sender role and session identifiers. READY completes the listener handshake. A matching DATA or PROBE can complete it if READY was lost. A second route may join after the first. Both routes share one sequence space per direction and one sliding receive history. Receivers acknowledge each valid reliable copy on its arrival route. Overlapping ranges and fragments below the history floor are rejected.

CLOSE is best effort. Inactivity expires the old state. Reconnection starts with new identifiers and clears queues, retry windows and incomplete assemblies. These identifiers correlate packets only. The protocol has no peer authentication or confidentiality.

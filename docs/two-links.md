# Two links between the nodes

With the transport module `qnot-sctp.so`, the nodes can be connected by two separate
networks. If one fails, the other one takes over, and the programs notice a short delay.
The default module `qnot-tcp.so` uses one network.

```mermaid
flowchart LR
    subgraph node1
        a1["vtnet0"]
        b1["vtnet1"]
    end
    subgraph node2
        a2["vtnet0"]
        b2["vtnet1"]
    end
    a1 == "first link:<br>all messages" === a2
    b1 -. "second link:<br>only checks, until<br>the first one fails" .- b2
```

## Starting it

```sh
qnotd -t sctp -o if=vtnet0+vtnet1 &
```

- The first interface of the list is the preferred one. Two are possible.
- Each interface has an address in a network of its own, for example `10.0.0.1` and `10.0.1.1`.
- All nodes use the same module. Nodes with `tcp` and nodes with `sctp` do not see each other.
- A node with one link can work with nodes that have two: `qnotd -t sctp -o if=vtnet0`.
- The image needs `/lib/dll/qnot-sctp.so`, and no other library. SCTP is a part of `io-sock`.

Use separate cables and switches. Two interfaces on one switch do not help when the
switch fails.

## When a link fails

SCTP gets an acknowledgement for each packet. If it does not come within 100 ms, SCTP sends the
packet again on the other link and continues there. The first link is checked from then on and
used again when it answers.

```mermaid
sequenceDiagram
    participant A as node1
    participant B as node2

    A->>B: request, first link
    B->>A: reply, first link
    Note over A,B: the first link fails
    A-xB: request, first link
    Note over A: 100 ms without an answer
    A->>B: the same packet, second link
    B->>A: reply, second link
    Note over A,B: the first link is back
    A->>B: check, first link
    B->>A: answer
    A->>B: request, first link
```

| Event | Effect on a call |
| --- | --- |
| The link in use fails | It takes up to about two times `rto` longer, 0.2 s by default. It does not fail |
| The other link fails | None |
| Both links fail for less than 3 s | It waits until one is back |
| Both links fail for longer | The [node is lost](node-lost.md): `EHOSTDOWN` |

No message is lost or executed twice by such a change. The test `links` of the
[lab](measurements.md) checks these cases.

## The time until the change

The option `rto=` sets the time without an acknowledgement in milliseconds, between 20 and 1000:

```sh
qnotd -t sctp -o if=vtnet0+vtnet1,rto=50 &
```

A short time makes the change faster. If it is too short, a slow answer of a busy node looks like a
failure. The packet is then sent twice, which costs time but does no harm. A change can take
twice this time, because the reply may need one, too.

## One link or two

| | `tcp` | `sctp`, one link | `sctp`, two links |
| --- | --- | --- | --- |
| A cable fails | Node lost after 3 s | Node lost after 3 s | Delay of up to about two times `rto` |
| [Certificates and TLS](certificates.md) | yes | yes | yes |
| [Priorities](priorities.md) | yes | yes | yes |
| Use on real hardware | not measured | not measured | not measured |

Without a second network, `tcp` is the better choice: it is the default.

## Known problem

In one test with `sctp`, one link and bulk data between two nodes, a third node declared both
of them lost for a moment, although the network worked. A call that ran at this time failed with
`EHOSTDOWN`. This happened once on emulated aarch64le nodes, and the cause is not known. Later
tests did not show it again.

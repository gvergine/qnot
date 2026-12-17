# The network protocol

Two nodes use UDP multicast to find each other and TCP or SCTP to exchange messages, which
TLS 1.3 encrypts. The version
of the protocol is a part of the announcement: nodes with another version do not see each
other.

## Finding the other nodes

Each node sends one line of text every second to the multicast group 239.255.42.1, port
7790:

```
QNOT5 HELLO node1 <instance>
QNOT5 BYE node1 <instance>
```

With the module `sctp` the line begins with `QNOT5-SCTP`, is sent on each link, and ends with the
addresses of the node:

```
QNOT5-SCTP HELLO node1 <instance> 10.0.0.1 10.0.1.1
```

`BYE` is sent once at the end. The instance is different each time `qnotd` starts, so a
node that restarts within three seconds is noticed, too. After the handshake of a session,
a node ignores `BYE` and a changed instance or address of the other node, because anybody
can send them. Then the end of the connections, or 3 s without an encrypted block of the
other node, ends the session (see [Sessions](#sessions)). A `HELLO` is no sign of life then,
for the same reason. This protection needs certificates: with `insecure`, announcements
start and end sessions as before the handshake, and nodes lose each other when the
announcements stop.

```mermaid
sequenceDiagram
    participant A as node1
    participant M as multicast group
    participant B as node2

    loop every second
        A->>M: HELLO node1
        M->>B: HELLO node1
    end
    Note over B: node1 appears in /net
    B->>A: connection, HELLO node2
    Note over A: node2 appears in /net,<br>if it was not there yet
    B->>A: request
    A->>B: connection, HELLO node1
    A->>B: reply
```

Each node opens one connection to each other node and sends on this one. Two nodes that use
each other thus have two connections, one for each direction. A connection starts when the
first message is sent.

## Greeting and TLS

The first block of each node is a text that is not encrypted: `QNOT5 tls` or `QNOT5 insecure`.
If the two differ, the session ends. With `QNOT5 insecure` the messages follow directly.

With TLS the handshake follows. The node whose name comes first in the order of bytes is the TLS
client. The TLS data of both directions travel in blocks over the two connections, so TLS does
not depend on TCP and works with every transport module.

```mermaid
sequenceDiagram
    participant A as node1 (TLS client)
    participant B as node2 (TLS server)

    A->>B: greeting "QNOT5 tls"
    B->>A: greeting "QNOT5 tls"
    A->>B: ClientHello
    B->>A: ServerHello, certificate, Finished
    A->>B: certificate, Finished
    Note over A,B: session is ready
    A->>B: records with requests
    B->>A: records with replies
```

- Both nodes send a certificate. Each one compares the name in it with that of the
  announcement.
- TLS adds 22 bytes to each block. A block still has at most 16 KiB with them.
- There is no resumption of earlier sessions, and no version before TLS 1.3.
- Each direction gets a [new key](certificates.md#new-keys-during-a-session) with the KeyUpdate
  message of TLS.
- Announcements are not encrypted and not signed. A forged one can start a handshake, which
  then fails, and so delay a new session. It cannot end a session after its handshake.

## Sessions

The time from the appearance of a node to its loss is a session. If a connection breaks, or
if a message may have been lost, the session ends on both nodes. All waiting calls then
fail with `EHOSTDOWN`, and all open files become invalid. Requests therefore need no time
limit, and nothing is repeated.

After the handshake, a node sends a block without a message (flag ALIVE) to each node that got
no block from it for one second (`-a`). Each block that the other node can decrypt is a sign of
life, and after the handshake the only one. So a session goes on when the announcements do not
arrive, for example when a switch drops multicast, and only the node itself can give this sign.
It also ends when the node fails, even if somebody else announces it.

## Frames, blocks and messages

```mermaid
flowchart TB
    subgraph M["message: at most 1 MiB"]
        direction LR
        h["label<br>16 bytes"] --- d["path request, or<br>QNX message as it is"]
    end
    subgraph B["blocks: at most 16 KiB each"]
        direction LR
        b1["block header, 16 bytes"] --- b2["part of the message"]
    end
    subgraph F["frame"]
        direction LR
        f1["length, type<br>8 bytes"] --- f2["block"]
    end
    M -- "is cut into" --> B
    B -- "each one is sent in" --> F
```

| Part | Fields | Byte order |
| --- | --- | --- |
| Frame | length (4 bytes), type (2): 1 HELLO, 2 DATA; zero (2) | network |
| Block | number of the message, offset, total length, flags (4 bytes each): 1 DROP, 2 ALIVE | native |
| Label | type (2), priority (2), number of the request (4), handle (4), status (4) | native |

Blocks of several messages can be mixed on one connection. The number of the message
and the offset put them together again.

Because most fields have the native byte order and QNX messages are passed on as they are,
all nodes must have the same byte order and word size.

## Messages

| Type | Direction | Meaning |
| --- | --- | --- |
| CONNECT | to the server | Open, remove, rename, link and other operations with a path. Contains the user, groups and security type of the program |
| IO | to the server | A QNX message for an open file |
| REPLY | to the client | Result of CONNECT or IO |
| CANCEL | to the server | The program was interrupted |
| CLOSE | to the server | The file was closed. Has no reply |
| EVENT | to the client | A file that `select()`, `poll()` or `ionotify()` waits for is ready |

[The way of a request](requests.md) shows them in order.

## Time limits

| | Time |
| --- | --- |
| Node without announcement and without a block | 3 s (`-l`) |
| Opening a connection | 1 s |
| One frame, from its first to its last byte | 10 s |
| Greeting and handshake | 10 s |
| An answer to a request | none |

## Source

The comments at the start of
[`tls.h`](https://github.com/gvergine/qnot/blob/master/src/qnotd/tls.h),
[`ip.c`](https://github.com/gvergine/qnot/blob/master/src/transport/ip/ip.c)
and [`proto.h`](https://github.com/gvergine/qnot/blob/master/src/qnotd/proto.h) are the
exact description.

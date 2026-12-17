# Writing a transport module

A transport module connects `qnotd` to a network. It is a shared object with one exported
symbol. qnot contains two, `qnot-tcp.so` and [`qnot-sctp.so`](two-links.md). Another module can use
another medium, and the rest of qnot stays the same.

```mermaid
flowchart LR
    subgraph qnotd
        C["qnotd<br>paths, users,<br>messages, priorities"]
        T["transport module<br>discovery,<br>delivery of blocks"]
    end
    C -- "start(), send(), end(),<br>trust(), stop()" --> T
    T -- "peer_up(), peer_down(),<br>block(), log()" --> C
    T <--> N(["medium"])
```

## Tasks

| The module | qnotd |
| --- | --- |
| Announces this node and finds others | Gives the name of the node |
| Reports when a node appears and is lost | Manages `/net`, ends waiting calls |
| Delivers blocks complete and in order | Cuts messages into blocks and chooses their order |
| Repeats what its medium loses | Never repeats anything |
| Carries blocks without looking at them | Checks certificates, encrypts the blocks |

## The interface

The header is
[`include/qnot/transport.h`](https://github.com/gvergine/qnot/blob/master/include/qnot/transport.h).
Its comments define each function. The module exports one structure:

```c
#include <errno.h>
#include <qnot/transport.h>

static int my_start(const struct qnot_host *host, const char *opts, void **ctx);
static int my_send(void *ctx, const char *peer, uint32_t session, unsigned prio,
                   const struct iovec *iov, int parts);
static void my_end(void *ctx, const char *peer, uint32_t session);
static void my_trust(void *ctx, const char *peer, uint32_t session);
static void my_stop(void *ctx);

const struct qnot_transport qnot_transport_entry = {
    .abi   = QNOT_TRANSPORT_ABI,
    .name  = "my",
    .start = my_start,
    .send  = my_send,
    .end   = my_end,
    .trust = my_trust,                  /* or NULL */
    .stop  = my_stop,
};
```

`qnotd -t my -o <options>` loads `/lib/dll/qnot-my.so` and passes the options to `start()`.
A module with another version of the interface is refused.

## One session

```mermaid
sequenceDiagram
    participant Q as qnotd
    participant T as module
    participant M as medium

    Q->>T: start(host, options)
    M->>T: node2 is heard
    T->>Q: peer_up("node2", address, session 1)
    Q->>T: send("node2", session 1, block)
    T->>M: block
    M->>T: block from node2
    T->>Q: block("node2", data)
    M--xT: connection broken
    T->>Q: peer_down("node2")
    Q->>T: send("node2", session 1, block)
    T-->>Q: ENOTCONN
    M->>T: node2 is heard again
    T->>Q: peer_up("node2", address, session 2)
```

`qnotd` ends a session itself with `end()` if it finds a fault that the module cannot see,
such as a refused certificate:

```mermaid
sequenceDiagram
    participant Q as qnotd
    participant T as module

    T->>Q: peer_up("node3", address, session 1)
    Note over Q: handshake, certificate refused
    Q->>T: end("node3", session 1)
    T->>Q: peer_down("node3")
```

## Rules

- If a block may have been lost, the module ends the session on both nodes. This is the
  most important rule: a program waits for a reply without a time limit and relies on it.
- The blocks for one node arrive in the order of sending. `qnotd` sends them one at a time.
  It sends to different nodes at the same time.
- No `block()` comes after the `peer_down()` of its session. The module waits for a running
  call first.
- `peer_up()` and `peer_down()` of one node do not overlap.
- The module keeps few blocks waiting. A more urgent block cannot pass those that it
  already has.
- After `end()` the module ends the session and calls `peer_down()`, if it has not done so.
  `qnotd` does not call `end()` from inside `block()`; there it returns `false` instead.
- `send()` may block. It returns `ENOTCONN` if the session ends.
- After `trust()` the other node has proved its name. Until the session ends, the module
  ignores what anybody can send, such as an announcement that the node stopped or
  restarted. Only the medium and the time `lost_ms` end the session then. Each block that
  `block()` accepts is a sign of life, and an announcement is none. `qnotd` sends a block
  at least every `announce_ms`.
- The `session` is never 0 and differs from that of the last session with this node.
- The module starts with the rights with which `qnotd` was started, usually root. After
  `start()`, `qnotd` changes its user. What needs root must happen in `start()`.

A module needs no encryption of its own. `qnotd` gives it blocks that are encrypted already,
and checks the name of the other node before it uses the session.

## Limits

| | |
| --- | --- |
| Block | 16384 bytes |
| Parts of a block in one `send()` | 4 |
| Name of a node | 63 characters |
| Priority | 1 to 255, for a medium that has priorities |

## Test

The [test scripts](measurements.md#the-tests) run with each of the two modules (`--transport`). Tests
like `files`, `equal`, `notify` and `lost` also apply to another module. Those with fake nodes use the
protocol of the modules directly and need a version for it in `tests/qnx/lab_net.c`.

A module for another protocol over IP needs only the functions that open, accept and end a
connection. [`src/transport/ip/ip.h`](https://github.com/gvergine/qnot/blob/master/src/transport/ip/ip.h)
describes them.

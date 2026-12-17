# The way of a request

A request passes three processes between the program and the server that owns the
file. `qnotd` on the node of the program sends it, `qnotd` on the other node
receives it, and `qnot-agent` executes it there as a local user.

```mermaid
flowchart TB
    subgraph node1
        direction LR
        P["program"] <-- "QNX messages" --> Q1["qnotd<br>with qnot-tcp.so"]
    end
    subgraph node2
        direction LR
        Q2["qnotd<br>with qnot-tcp.so"] <--> A["qnot-agent<br>as the local user"]
        A <-- "QNX messages" --> S["server:<br>file system, driver"]
    end
    node1 <-- "TCP" --> node2
```

| Process | Runs as | Task |
| --- | --- | --- |
| `qnotd` | user 65533 after its start | Owns `/net`, finds nodes, sends and receives requests, maps users |
| `qnot-agent` | the local user of the request | Checks the path and executes the requests. One process for each client node and local user |

`qnotd` never opens a file for another node. An error in the code that executes
requests therefore has the rights of the local user only.

## Open, read, close

The program opens `/net/node2/data/a`, reads once and closes the file.

```mermaid
sequenceDiagram
    box node1
    participant P as program
    participant Q1 as qnotd
    end
    box node2
    participant Q2 as qnotd
    participant A as qnot-agent
    participant S as server
    end

    P->>Q1: open()
    Q1->>Q2: CONNECT: path, user
    Note over Q2: finds the local user<br>in /etc/qnot.conf
    opt no agent for this user yet
        Q2->>A: start
    end
    Q2->>A: CONNECT
    Note over A: checks the path<br>against the allow lines
    A->>S: open()
    S-->>A: descriptor
    A-->>Q2: handle
    Q2-->>Q1: REPLY, handle
    Q1-->>P: descriptor

    P->>Q1: read()
    Q1->>Q2: IO, handle, message
    Q2->>A: IO
    A->>S: the same message
    S-->>A: data
    A-->>Q2: data
    Q2-->>Q1: REPLY, data
    Q1-->>P: data

    P->>Q1: close()
    Q1->>Q2: CLOSE, handle
    Q2->>A: CLOSE
    A->>S: close()
```

- The open carries the path and the user of the program. Later requests carry only the
  handle. A file therefore keeps the user who opened it, as a local file does.
- `qnotd` passes the messages of `read()`, `write()` and `devctl()` on as they are. It does
  not need to know the commands of a device. The exception are the messages of
  `select()`, `poll()` and `ionotify()`, which contain an event that is only valid on one
  node.
- `stat()`, `chmod()` and other calls with a path need one request, not three: the open,
  the message and the close travel together.

## The program waits, qnotd does not

The program stays blocked until the reply arrives. `qnotd` does not: it remembers the
program and serves the next one. A device that answers after a minute holds up only
the program that reads from it.

```mermaid
sequenceDiagram
    participant A as program A
    participant B as program B
    participant Q as qnotd (node1)
    participant N as node2

    A->>Q: read() from a serial port
    Q->>N: request 1
    Note over N: no input yet
    B->>Q: read() from a file
    Q->>N: request 2
    N-->>Q: reply 2
    Q-->>B: data
    Note over N: input arrives
    N-->>Q: reply 1
    Q-->>A: data
```

The number of the request links a reply to its program, so replies can come in any
order.

## A signal interrupts a call

If a signal reaches a program that waits, the call must end with `EINTR` as it does for
a local file. The request is then active on another node.

```mermaid
sequenceDiagram
    participant P as program
    participant Q1 as qnotd (node1)
    participant Q2 as qnotd (node2)
    participant A as qnot-agent

    P->>Q1: read()
    Q1->>Q2: IO, request 7
    Q2->>A: IO
    Note over A: waits in the server
    Note over P: signal
    Q1->>Q2: CANCEL, request 7
    Q2->>A: cancel
    Note over A: interrupts its own call
    A-->>Q2: EINTR
    Q2-->>Q1: REPLY 7, EINTR
    Q1-->>P: EINTR
```

The program gets the answer of the server and not one of `qnotd`. If the data arrives
just before the signal, the call returns the data.

## Programs of this node

`/net/node1/etc/hosts` on node1 is `/etc/hosts`. `qnotd` answers the open with this path,
and the program opens it directly. After the open, such a file costs no more than a
local one.

## In the source code

| File | Content |
| --- | --- |
| `src/qnotd/client.c` | Requests of the programs on this node |
| `src/qnotd/server.c` | Requests of other nodes, start and end of the agents |
| `src/qnotd/link.c` | Blocks, priorities |
| `src/qnotd/proto.h` | The messages between nodes |
| `src/qnot-agent/files.c` | Execution of the requests |

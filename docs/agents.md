# Agents and the rights of qnotd

`qnotd` does not execute the requests of other nodes itself. A separate process,
`qnot-agent`, does this with the rights of a local user. There is one agent for each pair
of client node and local user.

```mermaid
flowchart LR
    n1["node1"] --> Q
    n3["node3"] --> Q
    subgraph node2
        Q["qnotd<br>user 65533"]
        Q --> A1["qnot-agent<br>node1, user 2001"]
        Q --> A2["qnot-agent<br>node1, user 2002"]
        Q --> A3["qnot-agent<br>node3, user 2001"]
        A1 --> S["servers and<br>kernel"]
        A2 --> S
        A3 --> S
    end
```

This has three effects:

- The kernel and the servers see the local user. Modes, groups, access control lists and
  the security policy apply as for a local program.
- An agent that crashes affects one client node and one user. Its open files fail with
  `EBADF`, and the next open starts a new agent.
- Agents of different nodes do not share open files.

## The life of an agent

```mermaid
stateDiagram-v2
    direction LR
    working: working
    idle: idle, no open files
    [*] --> working: first request<br>of this user
    working --> idle: last file closed
    idle --> working: next request
    idle --> [*]: 30 s, or place needed
    working --> [*]: client node lost
```

The first request of a user takes longer than the next ones, because the agent has to
start. If a client node is lost, its agents end, and the system closes their files. A
program that `qnot-on` started for this node gets `SIGHUP`.

| | At most |
| --- | --- |
| Agents for one client node | 8, plus one for the descriptors of `qnot-on` |
| Agents on one node | 128 |
| Threads of one agent that execute requests | 64 |

If a ninth user of a node opens a file, an idle agent of this node ends and makes place. If
all eight have open files, the open fails with `EAGAIN`.

## How qnotd gives up root

```mermaid
flowchart TB
    subgraph root["as root"]
        direction LR
        a["read<br>qnot.conf"] --> b["attach<br>/net"] --> c["start the<br>transport<br>module"]
    end
    subgraph user["as user 65533"]
        direction LR
        d["accept<br>nodes"] --> e["start<br>agents"]
    end
    root -- "change of the user" --> user
```

Before the change, `qnotd` asks the system for a few rights with `procmgr_ability()`.
Each one is limited to certain values:

| Right | Values |
| --- | --- |
| Start a process as another user and group | Those of the `map` lines, and 65534 |
| Set supplementary groups | Those of the `map` lines |
| Set the type of a process | Those of the `map` lines |
| Send a signal to another user's process | `SIGPIPE`, to interrupt a call |
| Priorities above 63 | Only with a higher `-p` or `-P` |

An agent does not inherit them. With `map any same` the first two rows contain all users
except root, so such a line weakens this protection.

If `qnotd` cannot change its user, it ends. It never continues as root.

## An agent trusts nobody

- It accepts orders only from `qnotd`, and it ends if `qnotd` ends.
- It passes messages only for handles that it opened itself.
- It refuses messages that a program never sends through a file. On QNX an open file is a
  connection to a server, and for a file in `/proc` this server is the process manager,
  which also starts processes and maps memory.

## The agent for qnot-on

The standard input and output of `qnot-on` are opened by the program on the other node. They
belong to `qnot-on`, so no `map` line fits. An agent with the user 65534 passes them on. It
has no rights of its own and can use only descriptors that `qnot-on` registered for it.

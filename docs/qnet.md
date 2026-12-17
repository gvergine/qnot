# Differences from Qnet

QNX 8 does not include Qnet. qnot gives the part of Qnet that works with paths: files,
devices and the start of programs on other nodes. It does not extend the message passing of
the kernel, so `ConnectAttach()` to another node does not work. qnot is an independent
project and does not use the protocol of Qnet, so the two do not work together in one
network.

```mermaid
flowchart LR
    subgraph q8["qnot, QNX 8"]
        direction TB
        p2["open(), read(), devctl()"] --> d2["qnotd, owner of /net"]
        d2 --> n2(["network"])
        c2["ConnectAttach()"] -.-> x2["only this node"]
    end
    subgraph q7["Qnet, QNX 7.1"]
        direction TB
        p1["open(), read(), devctl()"] --> k1["message passing<br>of the kernel"]
        c1["ConnectAttach(),<br>MsgSend()"] --> k1
        k1 --> n1(["network"])
    end
```

## What to change when moving from QNX 7.1

| With Qnet | With qnot |
| --- | --- |
| `io-pkt` with `lsm-qnet.so`, or `mount -T io-pkt lsm-qnet.so` | `qnotd -o if=<interface> &` after `io-sock` |
| `/net/node2/dev/ser1` | The same path |
| `/net/node2.domain` | `/net/node2`. There are no domains |
| `on -f node2 command` | `qnot-on node2 command` |
| `on -n node2 command` | Not possible: the program file must be on node2 |
| `mapany=`, `maproot=` | [`map` lines](configuration.md#which-local-user-a-program-gets) in `/etc/qnot.conf`, for each node |
| Other nodes have access without configuration | Other nodes have **no** access without `/etc/qnot.conf` |
| `netmgr_strtond()`, `ND_LOCAL_NODE`, `ConnectAttach(nd, ...)` | A resource manager with a path |
| `name_open()` with `gns` | `/net/node2/dev/name/local/<name>` |
| Message queues with `mqueue` | Not possible |
| QoS with several links | One policy: with [two links](two-links.md) the second one takes over when the first fails |

## Programs that use MsgSend() directly

A server with a channel and a process id can be reached from its own node only. If it
attaches a path with `resmgr_attach()`, or with `name_attach()`, a client on another node can
open this path and use `MsgSend()` on the file descriptor:

```mermaid
flowchart LR
    subgraph node1
        C["client<br>fd = open(path)<br>MsgSend(fd, ...)"]
    end
    subgraph node2
        S["server<br>path /dev/myserver"]
    end
    C -- "/net/node2/dev/myserver" --> S
```

Messages with pointers, shared memory or events for the client do not work in this way.
Events work only for `select()`, `poll()` and `ionotify()`.

## Comparison of all functions

The article [qnot and
Qnet](https://gvergine.github.io/articles/qnot-and-qnet-functional-comparison) contains a
table of all functions.

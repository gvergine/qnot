# What qnot is

qnot makes the files and devices of one QNX 8 node available on the others. Each
node appears as a directory in `/net`. A program on node1 opens
`/net/node2/dev/ser1` and uses the serial port of node2 with the calls that it uses
for a local one.

```mermaid
flowchart LR
    subgraph node1
        P["program"] --> Q1["/net<br>qnotd"]
    end
    subgraph node2
        Q2["qnotd"] --> A["qnot-agent"] --> S["/dev/ser1<br>devc-ser8250"]
    end
    Q1 <-- "TCP" --> Q2
```

Every node runs the daemon `qnotd`. There is no central server: each node can use
the others, and each one decides what the others may do on it.

## What a program sees

The directory `/net` lists this node and all nodes that `qnotd` has found. What
follows the name of a node is a path on that node.

```mermaid
flowchart TB
    net["/net"] --> n1["node1<br>(this node)"]
    net --> n2["node2"]
    net --> n3["node3"]
    n1 --> r1["/ of node1"]
    n2 --> r2["/ of node2"]
    n3 --> r3["/ of node3"]
    r2 --> etc["etc/hosts"]
    r2 --> dev["dev/ser1"]
    r2 --> tmp["tmp/log"]
```

| Path on node1 | Meaning |
| --- | --- |
| `/net/node2/etc/hosts` | `/etc/hosts` of node2 |
| `/net/node2/dev/ser1` | `/dev/ser1` of node2 |
| `/net/node1/etc/hosts` | `/etc/hosts` of node1. `qnotd` sends the program to the local path |

Most programs need no changes and no new library. The shell, `cp`, `ls` and `cat`
work, and so does a program that uses `open()`, `read()`, `write()`, `stat()`,
`devctl()`, `select()` or `poll()`.

## When qnot helps

- A system used Qnet on QNX 7.1 to share files or devices, and moves to QNX 8.
- A program needs a device that is connected to another node, for example a serial
  port.
- A test runs the application on one node and simulated devices on another one.
- A shell script must collect files from several nodes or run programs there.

## What qnot is not

qnot is not Qnet. Qnet is a part of the QNX 7.1 network stack and extends the message
passing of the kernel to other nodes. qnot works above the kernel and sees only
operations on paths and open files.

| Function | Qnet | qnot |
| --- | --- | --- |
| Files and devices below `/net` | yes | yes |
| `devctl()`, `select()`, `poll()`, `ionotify()` | yes | yes |
| Running programs on other nodes | `on -f` | `qnot-on` |
| `ConnectAttach()` to a process on another node | yes | no |
| Message queues on other nodes | with `mqueue`, not with `mq` | no |
| Discovery of nodes on one network segment | yes | yes, UDP multicast |
| Encryption, authentication | no | yes, TLS 1.3 with certificates |
| Local user for a user of another node | `mapany`, `maproot` | one for each user or group, per node |

The article [qnot and Qnet](https://gvergine.github.io/articles/qnot-and-qnet-functional-comparison)
compares all functions.

qnot also does not decide which users exist on another node. A node verifies the name of
another node, but it has to believe this node which of its users makes a request. See
[Security](security.md).

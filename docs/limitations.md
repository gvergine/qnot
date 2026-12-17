# Limitations

qnot covers operations on paths and open files. This page lists what does not work and the
limits in numbers.

## Functions that do not work

| Function | Result | Instead |
| --- | --- | --- |
| `mmap()`, also starting a program from `/net` | `ENOSYS` | Copy the file, or use [qnot-on](programs.md) |
| Locks with `fcntl()` and `lockf()` | `ENOLCK` | `flock()` |
| inotify on files of other nodes, `tail -f` | No events | `select()`, `tail -F` |
| Controlling terminal: `tcgetpgrp()`, `tcsetpgrp()`, `tcgetsid()` | `ENOTTY` | |
| `ConnectAttach()` to a process on another node | Not possible | A resource manager with a path |
| Message queues, semaphores and sockets of other nodes | Not possible | TCP, or a resource manager |
| `kill()` with a process id of another node | Acts on a **local** process | `qnot-on node2 kill <pid>` |
| Rename or hard link between two nodes | `EXDEV` | `mv` copies and removes |

## Data with a meaning on one node only

- Pointers, file descriptors, process ids and physical addresses in the data of a
  `devctl()` are not valid on the other node.
- `ClockCycles()` and `CLOCK_MONOTONIC` of two nodes cannot be compared.
- `/net/node2/proc/self` is a `qnot-agent` of node2.

## Differences in details

- One `read()` or `write()` transfers at most 1 MiB and then returns a short count. Other
  messages above 1 MiB fail with `EMSGSIZE`.
- If the reply to a `MsgSend()` on a file descriptor is shorter than the buffer of the
  program, qnot fills the rest with zeros. The reply to a `devctl()` leaves the rest
  unchanged.
- `close()` of a file on another node does not wait for this node. The next call with another
  descriptor can overtake it. A write to a FIFO directly after the `close()` of its only
  reader can therefore succeed, where it fails with `EPIPE` on one node.
- After `qnot-agent` has run out of memory, reading a directory or `lseek()` on it can fail
  with `EBUSY`. The same call works if it is repeated.

## Network

- Who has access to the network can interrupt the traffic, see
  [Security](security.md#not-protected).
- If a part of the traffic is lost without a broken connection, a node notices it when the next
  data arrive. Until then the call waits.
- All nodes have the same byte order, word size and version of qnot.
- x86_64 and aarch64le nodes pass the tests for files, `devctl()`, `select()` and `poll()`
  with each other, but mixed networks are not a goal of the project.
- IPv4 only, and all nodes on one network segment that passes multicast, or on two with
  [`qnot-sctp.so`](two-links.md).
- Priorities have no effect on the network itself.
- With `qnot-sctp.so`, a node was once declared lost without a reason, see
  [Two links](two-links.md#known-problem).

## Load

| | Limit | Beyond it |
| --- | --- | --- |
| Nodes in a network | 64 | Further nodes are ignored |
| Local users of one client node at a time | 8 | `EAGAIN` |
| Requests of one client node that run | 64, the last 8 for more urgent ones | They wait |
| Requests of all nodes that run | 256 | They wait |
| Nodes that prove their names at the same moment | 8, each for at most 10 s | They try again with their next announcement |
| Incomplete messages from one node | 32 MiB | `ENOMEM` |
| Waiting requests of one client node | 256 requests, 16 MiB | `EAGAIN`; `ENOMEM` for `select()`, `poll()` and `ionotify()` |
| Files that a node keeps open for others | 1024 | Error of the open |
| Supplementary groups of a user | 8 | |
| Length of the name of a node | 63 | |

The limit of 8 is not a limit of nodes. A node needs its place for some milliseconds, until
both certificates are checked, and then leaves it to the next one. A computer without a
certificate can hold a place for 10 s. If it holds all eight, no new session starts, but those
that exist go on.

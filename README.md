# qnot

qnot is not Qnet.

qnot gives a QNX 8 node access to the files and devices of other QNX 8 nodes
through the path `/net/<node>/`. Qnet offered this path in QNX 7.1 and earlier.
QNX 8 does not include Qnet. qnot runs in user space, and programs need no
changes to use it.

```sh
ls /net
cat /net/node2/etc/hosts
cp /net/node2/tmp/log /net/node3/tmp/
echo hello > /net/node2/dev/ser1
```

![A snowball rolls over the consoles of four nodes](docs/snowball.gif)

The recording shows the consoles of four QEMU nodes. The script
[`snowball.sh`](tests/qnx/snowball.sh) runs on node1 only. It moves the file
`/tmp/snowball` from node to node and adds 1 MiB on each. It draws the ball on
`/net/<node>/dev/ser1`.

QNX and Qnet are trademarks of BlackBerry Limited. BlackBerry has no relation to
this project.

## Operation

Every node runs the daemon `qnotd`. The daemon is the resource manager for
`/net`. It loads a transport module, which finds the other nodes and carries
messages between them. The module `qnot-tcp.so` uses UDP multicast for discovery
and TCP for messages.

A program opens a path below `/net/node2/`. The local `qnotd` sends the request
to the `qnotd` on node2. That daemon opens the path on its own node and returns a
handle. The two daemons then forward each I/O message of the program to the
server that owns the file, and forward the reply to the program. Most messages
pass unchanged. This includes the data of a `devctl()`.

| File | Content |
| --- | --- |
| `include/qnot/transport.h` | Interface between `qnotd` and a transport module |
| `src/transport/tcp/` | `qnot-tcp.so`; the first comment describes the network protocol |
| `src/qnotd/` | `qnotd`; `proto.h` describes the requests between nodes |
| `src/qnot-on/` | `qnot-on`, which runs a command on another node |
| `src/testrm/` | `qnot-testrm`, a resource manager for tests |
| `tests/` | Test programs for the nodes and test scripts for the host |

## Supported platforms

qnot runs on x86_64 and aarch64le. The tests pass on QEMU nodes of both
architectures.

Nodes of both architectures also seem to work together in one network: files,
`devctl()`, `select()` and `poll()` pass the tests in both directions. Mixed
networks are not a goal of the project.

## Supported functions

- Files: open, read, write, seek, truncate, `stat()`, `statvfs()`.
- Directories and names: list, create, remove, rename, hard and symbolic links.
- Mode, owner and times of files.
- Devices: read, write, `devctl()`.
- `select()`, `poll()` and `ionotify()`. One call can wait for files on several
  nodes.
- Signals. A signal interrupts a call that blocks on another node.
- `dup()` and `fork()` with open files.

- Programs on other nodes, see [below](#programs-on-other-nodes).

A node appears in `/net` within about one second. It disappears after three
seconds without contact. Calls that wait for a lost node fail with `EHOSTDOWN`.
Files that were open on that node stay invalid after it returns.

`EHOSTDOWN` does not tell if the other node executed the call. The connection can
break before the request arrives, or before the reply returns. This applies to
every call that changes something, for example `write()`, `rename()` and
`devctl()`. If the link returns quickly, the other node can also execute the call
shortly after the program has seen the error. qnot never repeats a request, so no
call is executed twice. A call that returned success was executed. A program that
must know the result reads the state again when the node is back.

A program sees the restart of a server on another node as it sees a restart on
its own node. Calls on open files fail with `EBADF`, and the program must open the
path again.

## Limitations

- qnot has no authentication and no encryption. The remote node compares the uid
  and gid of the program with the owner and mode of the file. It ignores
  supplementary groups, ACLs and security policies. Use qnot only on a trusted
  network.
- Local servers see the credentials of `qnotd`, which runs as root. A check that a
  server makes for a single message does not see the uid of the program.
- A network has at most 64 nodes at a time.
- All nodes must have the same byte order and word size, and the same version of
  qnot.
- An event of `select()`, `poll()` or `ionotify()` is only valid on the node of
  the program. The server on the other node cannot deliver it. The local `qnotd`
  therefore keeps the event, and the remote `qnotd` registers its own event with
  the server and reports when it fires. Each wakeup costs one network message.
- A terminal on another node cannot be the controlling terminal of a program.
  `tcgetpgrp()`, `tcsetpgrp()` and `tcgetsid()` fail with `ENOTTY`.
- `mmap()` fails with `ENOSYS`. A node therefore cannot run a program from `/net`.
- Locks of `fcntl()` and `lockf()` fail with `ENOLCK`. They belong to a process,
  and the server on the other node sees only `qnotd`. Locks of `flock()` work.
- inotify does not work on remote files. `tail -f` from toybox needs inotify;
  `tail -F` works.
- qnot copies the data of a `devctl()` as bytes. A pointer, a file descriptor, a
  process id or a physical address in this data is only valid on the node of the
  program, and the server on the other node cannot use it.
- Process ids belong to one node. The entries of `/net/node2/proc` are processes
  of node2, and `kill()` with such a number acts on a local process. Use `qnot-on`
  to run `kill` on the other node. `/net/node2/proc/self` is the `qnotd` of node2.
- Each node has its own `ClockCycles()` and `CLOCK_MONOTONIC`. Values from two
  nodes cannot be compared.
- `ConnectAttach()` to a process on another node does not work. Message queues,
  semaphores and sockets on other nodes do not work either.
- `chown()` by a user other than root fails with `EPERM`. The QNX6 file system
  returns `EACCES`.
- The reply to `MsgSend()` on a file descriptor can be shorter than the buffer of
  the program. qnot then fills the rest of the buffer with zeros. The reply to a
  `devctl()` leaves the rest unchanged.
- One read or write transfers at most 1 MiB and then returns a short count. Other
  messages above 1 MiB fail with `EMSGSIZE`.
- A node executes at most 64 requests at the same time for each client node, and
  256 in total. It keeps at most 1024 files open for other nodes. Further
  requests wait: at most 256 requests and 16 MiB for each client node. Requests
  beyond that fail with `EAGAIN`, and `select()`, `poll()` and `ionotify()` with
  `ENOMEM`.

## Build

The build needs QNX SDP 8.0 and CMake 3.21 or later.

```sh
source ~/qnx800/qnxsdp-env.sh
cmake --preset qnx-x86_64          # or qnx-aarch64le
cmake --build build/qnx-x86_64
cmake --install build/qnx-x86_64   # writes to install/x86_64
```

A target image needs `qnotd` and `/lib/dll/qnot-tcp.so`. `io-sock` must run, and
the network interface must have an IPv4 address. `tests/lab/buildfiles/` contains
a complete example image for each architecture.

## Use

```sh
qnotd -t tcp -o if=vtnet0 &
ls /net
```

| Option | Default | Meaning |
| --- | --- | --- |
| `-n name` | hostname | Name of this node |
| `-t transport` | `tcp` | Transport module. Only `tcp` exists for now |
| `-o options` | | Options of the transport module, with commas between them |
| `-L dir` | `/lib/dll` | Directory of the transport modules |
| `-a ms` | 1000 | Interval between announcements |
| `-l ms` | 3000 | Time without contact after which a node is lost |
| `-S list` | | Fixed node names for tests |
| `-v`, `-q` | | More or less output |
| `-V` | | Print the version |

| Option of `qnot-tcp` | Default | Meaning |
| --- | --- | --- |
| `if=<name>` | first interface with IPv4, except loopback | Network interface |
| `group=<address>` | `239.255.42.1` | Multicast group |
| `port=<n>` | 7790 | UDP port for announcements |
| `tport=<n>` | 7791 | TCP port for messages, equal on all nodes |

`use qnotd`, `use qnot-tcp.so` and `use qnot-on` print these options on the target.

### Programs on other nodes

`qnot-on` runs a command on another node, as `on -f` did in QNX 7.1:

```sh
qnot-on node2 pidin
qnot-on node2 cat /etc/hosts | grep node1
qnot-on -d /tmp node2 ksh
```

- The command is a program of the other node. The variable `PATH` gives the
  directories to search there.
- It gets the arguments, the environment, the uid and the gid of `qnot-on`. It
  starts in the directory with the same path, or in the directory of the option
  `-d`. The directory must exist on the other node.
- It uses the standard input, output and error of `qnot-on`. These can be files,
  pipes or a terminal.
- `qnot-on` passes signals on, so Ctrl-C ends the command. It returns the exit
  status of the command.
- The command gets `SIGHUP` if `qnot-on` is killed or its node is lost. If the
  other node is lost, `qnot-on` returns 255.
- The command has no controlling terminal. A shell on the other node therefore
  works without job control.

## Tests

`tests/lab/lab.py` starts up to five QEMU nodes on one computer and runs the
tests through their serial consoles. It needs Python 3, QEMU, the SDP environment
and 1 GB of memory per node. The x86_64 nodes need KVM.

Build and install qnot first. Then build the image and start the tests:

```sh
mkifs -r install tests/lab/buildfiles/x86_64.ifs.build install/x86_64.ifs
tests/lab/lab.py --ifs install/x86_64.ifs --check install/x86_64/bin/qnot-check
```

All tests take about 30 minutes. `lab.py --help` lists them. For aarch64le,
replace `x86_64` with `aarch64le` and add `--arch aarch64le`.

The test `equal` runs the same calls on a local path and on a path of another
node. It compares the return values, `errno`, the data and the attributes. It
covers files, FIFOs, shared memory, a serial port, `/proc`, `/dev/null` and
`/dev/qnot-test`.

The test `latency` measures calls on another node. The table shows the times of
5000 `devctl()` calls without data, in milliseconds, on x86_64 nodes in QEMU.
Times on real hardware are different.

| Case | 50 % | 99 % | 99.9 % | Longest |
| --- | --- | --- | --- | --- |
| Local call | 0.004 | 0.007 | 0.013 | 0.015 |
| Remote call | 0.10 | 0.13 | 0.24 | 0.98 |
| Node 1 also runs 8 busy programs | 0.72 | 0.82 | 1.6 | 1.7 |
| Node 3 also moves bulk data | 0.16 | 0.77 | 0.84 | 3.2 |
| Node 1 also moves bulk data | 0.54 | 14 | 20 | 23 |

Bulk data are reads and writes of 1 MiB on node2. All messages from one node to
another use one connection, so a short message waits behind a long one. Smaller
reads and writes shorten this wait.

The following command starts one node for manual use. Its argument 1 selects the
name `node1` and the address 10.0.0.1. Start each node in its own terminal.

```sh
tests/lab/run_x86.sh 1 install/x86_64.ifs
```

`/tmp` in this image holds only plain files. Directories, links and FIFOs need a
disk. The script takes a QNX6 disk image as an optional third argument, and the
image mounts it read-only on `/config`.

`qnot-testrm` provides the device `/dev/qnot-test`. The command
`qnot-testrm -c /net/node2/dev/qnot-test` checks this device on node2.

## Licence

Apache-2.0. See [LICENSE](LICENSE).

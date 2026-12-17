# qnot

**qnot gives QNX 8 programs access to files and devices on other QNX 8 nodes through
the path `/net/<node>/`.** QNX 7.1 offered this path with Qnet, which QNX 8 does not
include. qnot is an independent open-source project. It runs in user space and covers a
part of Qnet. Most programs need no changes.

```sh
ls /net                                  # the nodes
cat /net/node2/etc/hosts                 # a file of node2
cp /net/node2/tmp/log /net/node3/tmp/    # from node2 to node3
echo hello > /net/node2/dev/ser1         # a serial port of node2
qnot-on node2 pidin                      # a program on node2
```

![A snowball rolls over the consoles of four nodes](docs/snowball.gif)

The recording shows four QEMU nodes. The script
[`snowball.sh`](tests/qnx/snowball.sh) runs on node1 only and uses the files and consoles
of the others.

## Uses

- Systems that shared files or devices with Qnet and move to QNX 8
- Programs that need a serial port or another device of a different node
- Tests in which simulated devices run on another node
- Scripts that collect files or start programs on several nodes

## What works

- Files, directories, links, modes, owners and times
- Devices: `read()`, `write()`, `devctl()`, and resource managers of your own
- `select()`, `poll()` and `ionotify()`, also for several nodes in one call
- Programs on other nodes, with their input, output, signals and exit status
- Priorities: a call runs on the other node at the priority of the caller
- Protection of the network: nodes prove their names with certificates, and TLS 1.3 encrypts
  the traffic
- Two networks: if one fails, the other one takes over, with the module `qnot-sctp.so`
- Access rights: each node maps the users of other nodes to local users, and works with
  QNX security policies

## What does not work

- `ConnectAttach()` to a process on another node
- `mmap()`, and so starting a program directly from `/net`
- Locks with `fcntl()` and `lockf()`; `flock()` works
- inotify, message queues, semaphores and sockets of other nodes

The manual lists [all limitations](docs/limitations.md) and the
[differences from Qnet](docs/qnet.md).

## Build

The build needs QNX SDP 8.0 and CMake 3.21 or later. qnot runs on x86_64 and aarch64le.

```sh
source ~/qnx800/qnxsdp-env.sh
cmake --preset qnx-x86_64          # or qnx-aarch64le
cmake --build build/qnx-x86_64
cmake --install build/qnx-x86_64   # writes to install/x86_64
```

To try it without hardware, start [two nodes in QEMU](docs/quick-start.md).

## Use

Each node needs `qnotd`, `qnot-agent`, `qnot-tcp.so`, a running `io-sock`, and a
[key with a certificate](docs/certificates.md); see
[Adding qnot to an image](docs/image.md). Start the daemon on every node:

```sh
qnotd -o if=vtnet0 &
```

The file `/etc/qnot.conf` of a node names its key and says what the others may do there.
These lines give every node the read access of the local user 1000:

```
tls key  /etc/qnot/node.key
tls cert /etc/qnot/node.crt
tls ca   /etc/qnot/ca.crt

node *
    allow r /
    map any to 1000:1000
```

## Documentation

| | |
| --- | --- |
| [Quick start](docs/quick-start.md) | Two nodes in QEMU |
| [Files and devices](docs/files-and-devices.md) | Use of `/net`, with serial ports |
| [Keys and certificates](docs/certificates.md) | Which nodes belong together |
| [Two links](docs/two-links.md) | A second network, SCTP |
| [Configuration](docs/configuration.md) and [recipes](docs/recipes.md) | Who may do what |
| [Security](docs/security.md) | What is protected and what is not |
| [How it works](docs/requests.md) | The way of a request, agents, protocol |
| [Error messages](docs/errors.md) | Causes and remedies |
| [Tests](docs/measurements.md) | The test lab, and how to measure on your own hardware |
| [All pages](docs/index.md) | |

Articles: [Using qnot](https://gvergine.github.io/articles/using-qnot),
[qnot and Qnet](https://gvergine.github.io/articles/qnot-and-qnet-functional-comparison),
[the security model](https://gvergine.github.io/articles/qnot-security-model),
[redundant networks](https://gvergine.github.io/articles/qnot-redundant-links),
[simulation and hardware in the
loop](https://gvergine.github.io/articles/qnot-simulation-and-hil).

## Licence

Apache-2.0. See [LICENSE](LICENSE). QNX and Qnet are trademarks of BlackBerry Limited.
BlackBerry has no relation to this project.

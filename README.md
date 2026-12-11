# qnot

*Qnet? Not quite.* `/net/<node>/` for QNX 8, in user space.

Every node that runs `qnotd` shows the other nodes of the network under
`/net`. The goal is that standard tools work on remote paths
(`ls /net/node2/tmp`, `cat /net/node2/etc/hosts > /net/node3/tmp/x`) without
recompiling anything. The design, the decisions and the acceptance tests are
in the design document.

QNX and Qnet are trademarks of BlackBerry Limited. qnot is independent and
not affiliated with or endorsed by BlackBerry or QNX.

## Status

Stage 1: discovery and message transport.

| Works | Not yet |
| --- | --- |
| `qnotd` registers `/net` and lists this node and every peer it hears | Paths below `/net/<node>/`: `open` fails with `ENOSYS` |
| Peers appear within one announcement interval and disappear after the lost timeout, or at once when they stop cleanly | `qnotd` does not send messages yet: it only logs the ones it receives |
| Transport modules loaded at run time (`qnot-tcp.so`) | Raw Ethernet transport |
| `qnot-tcp.so` delivers messages to a peer over TCP, in order, up to 1 MiB each, and reconnects after the peer restarts | |

## Components

| File | Platform | Role |
| --- | --- | --- |
| `include/qnot/transport.h` | any | Interface between `qnotd` and a transport module |
| `src/transport/tcp/qnot_tcp.c` → `qnot-tcp.so` | QNX, Linux | Discovery with UDP multicast; messages over TCP |
| `src/qnotd/qnotd.c` → `qnotd` | QNX | The daemon: resource manager for `/net`, node table |
| `tests/test_discovery.c` | Linux | Loads `qnot-tcp.so` and checks discovery on the loopback interface |
| `tests/test_messages.c` | Linux | Checks message delivery: order, size limits, concurrent senders, reconnection |

## Build

Host (Linux): builds the transport module and runs its tests.

```sh
cmake --preset host && cmake --build build/host && ctest --preset host
```

QNX:

```sh
source ~/qnx800/qnxsdp-env.sh
cmake --preset qnx-x86_64          # or qnx-aarch64le
cmake --build build/qnx-x86_64
cmake --install build/qnx-x86_64   # into install/x86_64
```

`qnotd` is installed in `sbin/`, `qnot-tcp.so` in `lib/`.

### As a banitsa submodule

banitsa builds `third_party/qnot` with its own toolchain file and installs it
into its stage, where `mkifs` finds both files by name. Buildfile lines:

```
[perms=0755] /usr/sbin/qnotd=qnotd
/lib/dll/qnot-tcp.so=qnot-tcp.so
```

`qnotd` needs `libsocket.so` for the tcp module, and `io-sock` running with an
IPv4 address on the interface.

## Run

```sh
qnotd &                       # name from the hostname, transport tcp
ls /net
```

| Option | Default | Meaning |
| --- | --- | --- |
| `-n name` | hostname | Node name under `/net` |
| `-t transport` | `tcp` | Load `<dir>/qnot-<transport>.so`; `none` runs without a transport |
| `-o options` | | Transport options, comma-separated |
| `-L dir` | `/lib/dll` | Directory of the transport modules |
| `-a ms` | 1000 | Announcement interval |
| `-l ms` | 3000 | A peer not heard for this long is removed |
| `-S list` | | Add fixed nodes, comma-separated, for tests without a network |
| `-v`, `-q` | | More or less output on stderr |

Options of `qnot-tcp`:

| Option | Default | Meaning |
| --- | --- | --- |
| `if=<name>` | first non-loopback IPv4 interface | Interface to use |
| `group=<a.b.c.d>` | `239.255.42.1` | Multicast group for announcements |
| `port=<n>` | 7790 | UDP port for announcements |
| `tport=<n>` | 7791 | TCP port for messages; 0 picks a free port, which is announced |

Example: `qnotd -o if=vtnet0` or, without a network, `qnotd -t none -S node2,node3`.

## Protocol of qnot-tcp

### Discovery

One UDP datagram, plain text, sent to the multicast group:

```
QNOT1 HELLO <name> <tport>\n   every announce interval
QNOT1 BYE <name>\n             once, when qnotd stops cleanly
```

Names contain only letters, digits, `-`, `_` and `.`, up to 63 characters.
`<tport>` is the TCP port the node listens on; if it is missing, 7791 is
assumed. Other datagrams are ignored.

### Messages

Each node listens on its TCP port. To send to a peer, a node opens one
connection to it and keeps it; messages from a peer therefore arrive in the
order they were sent. Every frame is an 8-byte header in network byte order,
then the payload:

| Field | Size | Meaning |
| --- | --- | --- |
| length | 4 bytes | Payload length, at most 1 MiB |
| type | 2 bytes | 1 = HELLO (payload: the sender's name), 2 = DATA (payload: one message) |
| zero | 2 bytes | Reserved |

HELLO is the first frame on every connection. A frame that breaks these rules
closes the connection. When a peer is lost, says goodbye or announces a new
address or port, the connection to it is closed and the next message opens a
new one.

## License

Apache-2.0. See [LICENSE](LICENSE).

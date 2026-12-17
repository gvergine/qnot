# Starting qnotd: options, network, priorities

`qnotd` starts as root with one command:

```sh
qnotd -o if=vtnet0 &
```

It reads its configuration file and its [key](certificates.md), attaches `/net`, starts the transport module, changes to its own user and then accepts
other nodes. With a [security policy](security-policy.md) it can start without root.

## Options of qnotd

| Option | Default | Meaning |
| --- | --- | --- |
| `-c file` | `/etc/qnot.conf` | [Configuration file](configuration.md) |
| `-n name` | host name | Name of this node: letters, digits, `-`, `_` and `.`, at most 63 characters |
| `-o options` | | Options of the transport module, with commas between them |
| `-t transport` | `tcp` | Transport module: `tcp`, or `sctp` for [two links](two-links.md). `none` runs without a network |
| `-L dir` | `/lib/dll` | Directory of the transport modules |
| `-A path` | `/usr/sbin/qnot-agent` | Program that executes the requests of other nodes |
| `-a ms` | 1000 | Interval between announcements |
| `-l ms` | 3000 | Time without contact after which a node is lost. More than `-a` |
| `-p priority` | 63 | Highest priority for requests of other nodes |
| `-P priority` | 21 | Priority of the threads for the network |
| `-S list` | | Adds fixed names to `/net`, for tests without a network |
| `-v`, `-q` | | More or less output |
| `-V`, `-h` | | Version, help |

## Options of the transport module

They follow after `-o`, for example `-o if=vtnet0,port=7800`.

| Option | Default | Meaning |
| --- | --- | --- |
| `if=name` | first interface with an IPv4 address, except loopback | Network interface. With `sctp`, two are possible: `if=vtnet0+vtnet1` |
| `group=address` | 239.255.42.1 | Multicast group for announcements |
| `port=n` | 7790 | UDP port for announcements |
| `tport=n` | 7791 | TCP or SCTP port for messages, equal on all nodes |
| `sndbuf=n` | 32768, with `sctp` 36864 | Bytes that are on the way to a node at most |
| `rto=n` | 100 | Only `sctp`: milliseconds without an answer after which a packet is [sent again](two-links.md#the-time-until-the-change) |

`use qnotd`, `use qnot-tcp.so` and `use qnot-sctp.so` print these options on the target.

## Choosing the interface

Give `if=` on every node with more than one interface. Without it, the module takes the
first one, which may not be the one to the other nodes.

```mermaid
flowchart LR
    subgraph node1
        Q["qnotd -o if=vtnet1"]
        a["vtnet0"]
        b["vtnet1"]
        Q --- b
    end
    a --- V(["vehicle or<br>office network"])
    b --- L(["network of<br>the nodes"])
```

`qnotd` accepts connections and joins the multicast group on the chosen interface only. The
UDP port for announcements is open on all interfaces. A firewall should close it on the
others: announcements are not protected, and forged ones can
[disturb the nodes](security.md#not-protected).

## Two groups of nodes on one network

Nodes with different ports do not see each other:

```sh
qnotd -o if=vtnet0 &                           # first group
qnotd -o if=vtnet0,port=7800,tport=7801 &      # second group
```

This avoids confusion between two test benches. Two groups with different CAs do not accept
each other either, and this is a protection.

## How fast a lost node is noticed

`-l` is the longest time that a program waits for a node without power. Shorter times
make more announcements necessary:

```sh
qnotd -a 200 -l 1000 -o if=vtnet0 &
```

If `-l` is too short, a node under heavy load counts as lost although it runs. Three
announcements per `-l` are a minimum. Use the same values on all nodes, because each node
applies its own `-l` to the announcements of the others.

## Priorities

A request of another node runs at the priority of the program that makes it, but at most
at the one of `-p`.

| Option | Effect of a higher value |
| --- | --- |
| `-p` | Urgent programs of other nodes can pass more programs of this node |
| `-P` | The network part of `qnotd` runs before more programs of this node |

Values above 63 need a local user with root rights in `qnot.conf`, as everywhere in QNX.
[Priorities and blocks](priorities.md) explains the effect on long and short
messages.

## Output

A running `qnotd` writes its messages to `slogger2`, in the buffer set `qnotd`. Its
agents use the buffer set `qnot-agent`. `slog2info` shows them, and with `-w` also the
messages that come later:

```sh
slog2info -b qnotd                      # what qnotd has written so far
slog2info -w -b qnotd -b qnot-agent &   # and on, for example on the console
```

It reports nodes that come and go:

```
node1 serving /net (transport tcp)
peer up: node2 (10.0.0.2)
peer down: node2
```

With `-q` it writes errors only. With `-v` it also writes the reason for refused
requests. Its standard error is only for the reasons why it does not start, such as an
error in `qnot.conf`, and `-V` and `-h` print to the standard output. [Error messages](errors.md) lists all messages.

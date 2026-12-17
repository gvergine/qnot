# Command reference

Each command prints its help on the target with `use <name>`, for example `use qnotd`.

## qnotd

Makes other nodes available under `/net`, and the files of this node on the others. One
process on each node.

```
qnotd [-c file] [-n name] [-t transport] [-o options] [-L dir] [-a ms] [-l ms]
      [-p priority] [-P priority] [-S node,node,...] [-A path] [-v | -q]
qnotd -h | -V
```

[Starting qnotd](running-qnotd.md#options-of-qnotd) describes the options.

| Signal | Effect |
| --- | --- |
| `SIGTERM`, `SIGINT` | Tells the other nodes, ends the agents and then `qnotd` |

## qnot-tcp.so, qnot-sctp.so

The transport modules for IP networks: `tcp` for one network, `sctp` for one or
[two](two-links.md). `qnotd` loads one of them; the options follow after `-o`. See
[Options of the transport module](running-qnotd.md#options-of-the-transport-module).

## qnot-agent

Executes the requests of other nodes as a local user. `qnotd` starts it. It does not work if
a user starts it.

## qnot-on

Runs a command on another node.

```
qnot-on [-d directory] node command [argument...]
qnot-on -h | -V
```

| Option | Meaning |
| --- | --- |
| `-d directory` | Directory on the other node in which the command starts. The default is the path of the current directory |
| `-h`, `-V` | Help, version |

| Exit status | Meaning |
| --- | --- |
| Status of the command | The command ended |
| 128 + n | Signal n ended the command |
| 126, 127 | The command cannot be executed, was not found |
| 255 | `qnot-on` failed, or the other node was lost |

[Running programs on other nodes](programs.md) explains its use.

## /etc/qnot.conf

Lists what other nodes may do. See [all lines](configuration.md#all-lines).

## Paths

| Path | Content |
| --- | --- |
| `/net` | One directory for each node, with this one |
| `/net/<node>/...` | A path on this node |
| `/net/<node>/proc` | Processes of this node |

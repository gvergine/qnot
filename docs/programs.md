# Running programs on other nodes: qnot-on

`qnot-on` runs a command on another QNX 8 node, as `on -f` did with Qnet in QNX 7.1:

```sh
qnot-on node2 pidin
qnot-on node2 cat /etc/hosts | grep node1
qnot-on -d /tmp node2 ksh
```

The configuration file of the other node must allow it with the line
[`run`](configuration.md#programs).

## Where things come from

```mermaid
flowchart TB
    subgraph node1
        direction LR
        T["terminal, file<br>or pipe"] --- O["qnot-on"]
    end
    subgraph node2
        direction LR
        C["command"] --- F["files, devices<br>of node2"]
    end
    node1 <-- "to node2: arguments, environment,<br>signals, standard input<br>to node1: standard output and error,<br>exit status" --> node2
```

| | Comes from |
| --- | --- |
| The program file | The other node. It is searched there with the `PATH` of `qnot-on` |
| Arguments and environment | `qnot-on` |
| Standard input, output and error | `qnot-on`. They can be files, pipes or a terminal |
| Current directory | The same path on the other node, or the directory of `-d`. It must exist there |
| User and groups | The `map` line of the other node |
| Priority | `qnot-on`, limited by the option `-p` of `qnotd` on the other node |

Pipes and redirections therefore work as with a local program:

```sh
tar -cf - /data/log | qnot-on node2 tar -xf - -C /data/backup
```

## Exit status

`qnot-on` returns the exit status of the command.

| Status | Meaning |
| --- | --- |
| 0 to 125 | Status of the command |
| 126 | The command cannot be executed |
| 127 | The command was not found on the other node |
| 128 + n | Signal n ended the command |
| 255 | `qnot-on` failed, or the other node was lost |

## Signals and the end of a program

```mermaid
sequenceDiagram
    participant U as terminal
    participant O as qnot-on (node1)
    participant C as command (node2)

    U->>O: Ctrl-C (SIGINT)
    O->>C: SIGINT
    C-->>O: ended by signal 2
    O-->>U: exit status 130
    Note over O,C: If qnot-on is killed<br>or node1 is lost
    O--xC: SIGHUP
```

- Signals that reach `qnot-on` go to the command.
- If `qnot-on` ends or its node is lost, the command gets `SIGHUP`. A command that
  must continue has to ignore this signal.
- If the node of the command is lost, `qnot-on` returns 255. If the link was cut and node2
  still runs, the command gets `SIGHUP` there.

The command has no controlling terminal. A shell on the other node works, but without
job control and without Ctrl-Z.

## Protection of the standard input and output

The command opens the standard input and output of `qnot-on` over the network. For each of
them `qnotd` creates a random number of 64 bits. It is valid for the node of the command
only, for one open, and while `qnot-on` runs. The configuration file of the node of
`qnot-on` needs no entry for this.

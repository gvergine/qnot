# Who may do what: the configuration file

The file `/etc/qnot.conf` of a node lists what the other nodes may do **on this
node**. Without an entry for a node, that node has no access. The file does not limit
what this node does on the others.

The file starts with the [keys and certificates](certificates.md) of the node, which every
node needs. For a first test, these lines give every node read access:

```
tls key  /etc/qnot/node.key
tls cert /etc/qnot/node.crt
tls ca   /etc/qnot/ca.crt

node *
    allow r /
    map any to 1000:1000
```

Each program of another node then works here as the local user 1000 and can read what
this user can read. The other examples of this page leave out the `tls` lines.

## Three questions for each request

A request must pass three checks. The first two use the file. The third one is the
usual check of the system.

```mermaid
flowchart TB
    R(["user 1000 of node1 writes /data/exchange/a"]) --> N
    N["Entry for node1 or for * ?"] -- yes --> M
    M["map line for this user?"] -- "yes: local user 2002" --> P
    P["allow rw line for this path?"] -- yes --> K
    K["May user 2002 write this file?"] -- yes --> OK(["done"])
    N -- no --> E(["EACCES from qnot"])
    M -- no --> E
    P -- no --> E
    K -- no --> F(["error of the local server,<br>mostly EACCES"])
```

| Check | Where | Line |
| --- | --- | --- |
| Who is it here? | `qnotd` | `map` |
| May this node use the path? | `qnot-agent` | `allow` |
| May the local user do this? | kernel and local server | none: mode, groups, ACL, security policy |

The third check is the main protection. Give a node a local user that has only the
rights which the node needs.

## An example

```
user 900:900                     # qnotd after its start

node node1
    allow r   /dev/speed
    allow rw  /data/exchange
    map uid=1000 to 2002:2002 groups 3000
    map gid=50   to 2001:2001

node node3
    allow r   /data/log
    map any      to 2003:2003
    run                          # qnot-on may start programs
```

- node1 can read `/dev/speed`, and read and write below `/data/exchange`. Its user 1000
  is the local user 2002, and the members of its group 50 are the local user 2001. All
  other users of node1, including root, have no access.
- node3 can read below `/data/log` and start programs. All its users are the local user
  2003.
- All other nodes have no access.

## Which entry applies to a node

`node <name>` starts the entry for one node. `node *` is the entry for all nodes
without one of their own. The entries are not combined: if `node1` has an entry,
the lines of `node *` do not apply to it.

## Which local user a program gets

`qnotd` goes through the `map` lines from top to bottom and takes the first one that
matches.

```mermaid
flowchart LR
    subgraph node1["node1: programs"]
        a["uid 1000, gid 100"]
        b["uid 77, gid 50"]
        c["uid 0 (root)"]
    end
    subgraph node2["node2: local users"]
        x["2002:2002<br>groups 3000"]
        y["2001:2001"]
        z["no access"]
    end
    a -- "map uid=1000 to 2002:2002 groups 3000" --> x
    b -- "map gid=50 to 2001:2001" --> y
    c -- "no line matches" --> z
```

| Line | Matches |
| --- | --- |
| `map uid=<n> ...` | The effective uid of the program |
| `map gid=<n> ...` | Its effective gid. Supplementary groups do not count |
| `map type=<name> ...` | Its type in the security policy of its own node |
| `map any ...` | Every program |

| End of the line | Local user |
| --- | --- |
| `to <uid>:<gid>` | This user, without supplementary groups |
| `to <uid>:<gid> groups <n> ...` | The same, with up to 8 supplementary groups |
| `same` | The uid, gid and supplementary groups of the program. Never uid 0 |
| `... type <name>` | Also sets the type in the security policy of this node |

### Root

Root of another node is an ordinary user here. It is root only with a line such as
`map uid=0 to 0:0`, and `qnotd` then prints a message at its start. `map any same` does
not match uid 0.

### Users that a line cannot give

`qnotd` refuses a file that gives its own user, by default 65533, or the user 65534. It
uses 65534 for the standard input and output of `qnot-on`. No other program should run
as one of these two users, because processes of the same user have power over each
other.

## Which paths a node may use

`allow r <path>` and `allow rw <path>` cover the path and everything below it. If
several lines cover a path, the longest one applies.

```
node node1
    allow rw /data
    allow r  /data/calibration
```

```mermaid
flowchart TB
    root["/<br>no access"] --> data["/data<br>rw"]
    root --> etc["/etc<br>no access"]
    data --> log["/data/log<br>rw"]
    data --> cal["/data/calibration<br>r"]
    cal --> f["/data/calibration/a.bin<br>r"]
```

- `allow r` refuses changes to the content, the names, the mode, the owner and the times
  of files.
- `allow r` does not limit `devctl()`. The server that owns the device decides if it
  accepts a command.
- `qnot-agent` resolves symbolic links first and then compares the result with the list.
  A link in `/data` that leads to `/etc` gives no access to `/etc`.
- A user who can change links in an allowed directory can replace one between this
  check and the use of the path. The list is therefore the second protection, and the
  rights of the local user are the first one.
- A path that gives access to `/proc` gives control over the other processes of the
  local user.

## Programs

With the line `run`, the users of this node can start programs here with `qnot-on`. The
program has the local user of the `map` line. The `allow` lines do not limit the
program, only its user does. `run` also lets the node list the root directory, which
`qnot-on` has to open.

## All lines

| Line | Meaning |
| --- | --- |
| `tls key <file>` | Private key of this node. Nobody except its owner may have access to the file |
| `tls cert <file>` | Certificate of this node |
| `tls ca <file>` | Certificates of the CAs that this node trusts |
| `tls crl <file>` | [Revoked certificates](certificates.md#take-the-access-from-a-node). Optional |
| `tls dates ignore` | Do not check the [dates](certificates.md#the-clock) of certificates. Optional |
| `tls rekey <size> <time>` | When a session gets [new keys](certificates.md#new-keys-during-a-session). The default is `1G 1h` |
| `insecure` | [No TLS](certificates.md#a-network-without-certificates). Replaces all `tls` lines |
| `user <uid>:<gid>` | User of `qnotd` after its start. Once, before all `node` lines. The default is 65533:65533 |
| `node <name>`, `node *` | Starts an entry |
| `allow r <path>` | Read access to the path and everything below it |
| `allow rw <path>` | Read and write access |
| `map <who> to <uid>:<gid> [groups <gid> ...] [type <name>]` | Local user |
| `map <who> same [type <name>]` | Local user with the numbers of the other node |
| `run` | `qnot-on` may start programs |
| `# ...` | Comment, also at the end of a line |

Each `tls` line and `insecure` can appear once, before all `node` lines. The names of files
are absolute paths. `qnotd` needs either the first three `tls` lines or `insecure`, except
with `-t none`.

`qnotd` reads the file once, at its start. The option `-c` gives another file. An error
ends `qnotd` with a message that names the line:

```
qnotd: /etc/qnot.conf:4: expected: allow r|rw <path>
```

## If access is refused

Start `qnotd` on the node of the files with the option `-v`. It then writes a line to
slog2 for each request whose user has no `map` line:

```
node1, user 1000, group 100, type "": no access
```

| Observation | Probable cause |
| --- | --- |
| `Permission denied` and this message | No entry for the node, or no `map` line for the user |
| `Permission denied` without the message | No `allow` line for the path, or the local user lacks the right |
| `Resource temporarily unavailable` | More than 8 local users of one node have open files |
| `ls /net` does not list the node | Not a matter of this file: the nodes have not found or not [accepted](errors.md#a-node-does-not-appear-in-net) each other |

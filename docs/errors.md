# Error messages and their causes

Most problems belong to one of three groups: a node does not appear in `/net`, access is
refused, or a call fails later. Start `qnotd` with `-v` to see more messages.
`slog2info -b qnotd` shows them. If `qnotd` does not start, the reason is on its standard
error.

## A node does not appear in /net

```mermaid
flowchart TB
    A{"/net exists?"} -- no --> A1["qnotd does not run:<br>read its message"]
    A -- yes --> B{"ping works?"}
    B -- no --> B1["address, cable,<br>driver"]
    B -- yes --> C{"same qnotd -V<br>on both nodes?"}
    C -- no --> C1["install the<br>same version"]
    C -- yes --> D{"names differ?"}
    D -- no --> D1["host name<br>or -n"]
    D -- yes --> R{"message 'refused'<br>on one of them?"}
    R -- yes --> R1["certificate: see<br>the table below"]
    R -- no --> E{"interface and<br>ports right?"}
    E -- no --> E1["options if=, group=,<br>port=, tport="]
    E -- yes --> F["no multicast<br>in the network"]
```

Some switches, virtual networks and wireless networks do not pass multicast.

### A node was refused

Read the messages on both nodes. The one that refuses knows the reason.

| Message | Cause |
| --- | --- |
| `<node> refused: certificate has expired`, `... is not yet valid` | The certificate, or the [clock](certificates.md#the-clock) of this node |
| `<node> refused: hostname mismatch` | The certificate does not contain the name that the node announces |
| `<node> refused: unable to get local issuer certificate`, `... self-signed certificate ...` | Another CA has signed the certificate |
| `<node> refused: certificate revoked` | It is in the list of `tls crl` |
| `<node> refused: CRL has expired` | The list of this node is too old |
| `<node> refused: this node was refused: ...` | The other node refuses the certificate of this one. The reason is in its messages |
| `<node> refused: another greeting (...)` | One node has the line `insecure` and the other one certificates |
| `<node> refused: a message that this node cannot handle` | No memory, or the other node does not follow the protocol. The session ends |
| `<node> refused: no handshake within 10 s` | The connection works in one direction only, or the other computer is not a node |
| `<node> refused: 8 other handshakes are in progress` | Many nodes start at once. They try again by themselves. See [Load](limitations.md#load) |

## Errors of a program

| Error | Text | Cause |
| --- | --- | --- |
| `EHOSTDOWN` | Host is down | The node was lost. The call was executed [once or not at all](node-lost.md#was-the-call-executed). Open the file again |
| `ENOENT` for `/net/node2` | No such file or directory | The node is not in `/net` |
| `EACCES` | Permission denied | No entry, no `map` line, no `allow` line, or the local user lacks the right. See [If access is refused](configuration.md#if-access-is-refused) |
| `EPERM` | Operation not permitted | The [security policy](security-policy.md#if-something-is-refused), or an operation for the owner only |
| `EBADF` | Bad file descriptor | The server on the other node was started again, or an agent ended. Open the file again |
| `EAGAIN` | Resource temporarily unavailable | Too many requests or local users, see [Load](limitations.md#load) |
| `ENOMEM` from `poll()` | Not enough memory | The same for `select()`, `poll()` and `ionotify()` |
| `ENOLCK` | No locks available | Lock with `fcntl()` or `lockf()`. Use `flock()` |
| `ENOSYS` | Function not implemented | `mmap()`, for example when a program is started from `/net` |
| `ENOTTY` | Inappropriate I/O control operation | Job control on a terminal of another node |
| `EXDEV` | Improper link | Rename or link between two nodes |
| `EMSGSIZE` | Message too long | A message above 1 MiB |
| `EIO` from a terminal | Input/output error | `qnotd` was started in the background of the shell that uses this terminal |

## Messages of qnotd at its start

| Message | Cause |
| --- | --- |
| `<file>:<line>: ...` | Error in the [configuration file](configuration.md#all-lines). `qnotd` ends |
| `<file>: needs the lines tls key, tls cert and tls ca, or the line insecure` | [Keys and certificates](certificates.md) are missing, or the file does not exist. `qnotd` ends |
| `<key>: others have access to this key: chmod 600` | The key must be readable for its owner only |
| `<key>: does not belong to the certificate` | Key and certificate are from two nodes |
| `<cert>: not for the node <name> ...` | The certificate does not contain the name of this node as `subjectAltName` |
| `<cert>: <reason>, with the CA of <ca>` | This node would refuse its own certificate: another CA, dates or revoked. For dates the message contains the clock of the node |
| `<file>: not a certificate`, `not a key`, `not a CA certificate`, `not a list of revoked certificates (CRL)` | The file has another content or format. qnot reads PEM |
| `insecure: without TLS, any computer ...` | The line `insecure`. Only a warning |
| `no /etc/qnot.conf: other nodes have no access to this one` | The file does not exist. `qnotd` continues only with `-t none` |
| `node <name> can be root here` | A `map` line gives root to this node. Only a warning |
| `need 0 < announce_ms < lost_ms` | `-l` must be larger than `-a` |
| `resmgr_attach /net: Operation not permitted` | `qnotd` was not started as root, and has no security type that allows `/net` |
| `no such priority` | Value of `-p` or `-P` |
| `cannot load <path>: ...` | The transport module is not in `/lib/dll`. See `-L` |
| `transport ABI <n>, expected <m>` | Module of another version of qnot |
| `qnot-tcp: no IPv4 interface ...`, the same with `qnot-sctp` | No interface with an address, or the name after `if=` is wrong. Start `qnotd` after the network |
| `qnot-tcp: listen on port <n>: Address already in use`, the same with `qnot-sctp` | Another `qnotd` runs already, or another program uses the port |
| `qnot-tcp: at most 1 interface` | [Two links](two-links.md) need `-t sctp` |
| `twice the same interface: <name>` | The names after `if=` are equal |
| `cannot change to user <n>: ...` | `qnotd` has a security type and was started as root. [Start it as its user](security-policy.md#set-up) |
| `the security policy has no type qnot_fds_t. qnot-on does not work here` | [The type](security-policy.md#rules-to-know) is missing. Everything else works |
| `/dev/random: ... qnot-on does not work here` | `random` does not run |

## Messages of qnotd later

| Message | Cause |
| --- | --- |
| `peer up: <node> (<address>)` | The node was found |
| `peer down: <node>` | The node was lost or stopped |
| `<node> refused: ...` | See [A node was refused](#a-node-was-refused) |
| `<node>: encryption failed`, `no memory for TLS with <node>` | No memory. The session ends, and the nodes meet again |
| `new key for <node>` | With `-v`: the session has [new keys](certificates.md#new-keys-during-a-session) |
| `cannot start /usr/sbin/qnot-agent: ...` | The file is not in the image or cannot be executed, or the policy refuses it |
| `agent <pid> for <node>, user <n>, has ended, status <s>` | An agent crashed or was killed. The next request starts a new one |
| `node table full`, `peer table full` | More than 64 nodes |
| `<node>, user <n>, group <n>, type "...": no access` | With `-v`: no `map` line for this user |
| `<node> has no right to this descriptor` | With `-v`: a node tried to use the input or output of a `qnot-on` without a valid key |

## Messages of qnot-on

| Message | Cause |
| --- | --- |
| `/net: qnotd does not run` | No `qnotd` on this node |
| `<node>: no such node` | The node is not in `/net` |
| `<node>: Permission denied` | The other node has no `run` line or no `map` line for this user |
| `<directory>: ...` | The directory does not exist on the other node, or its user cannot read it. Use `-d` |
| `<command>: No such file or directory` | The command is not in the `PATH` on the other node |
| `<node>: Host is down` | The node was lost. The status is 255 |

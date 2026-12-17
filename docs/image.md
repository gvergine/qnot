# Adding qnot to a QNX 8 image

An image needs two programs and one library from qnot, a configuration file, and a key with
certificates. The network must run before `qnotd` starts.

## Files

```mermaid
flowchart TB
    C["/etc/qnot.conf<br>who may do what"] -.-> D
    K["node.key, node.crt, ca.crt<br>(made by you)"] -.-> D
    D["/usr/sbin/qnotd"] -- loads --> T["/lib/dll/qnot-tcp.so"]
    D -- starts --> A["/usr/sbin/qnot-agent"]
    D --- L["libsecpol.so.1, libssl.so.3,<br>libcrypto.so.3, libslog2.so.1<br>(from the SDP)"]
    O["/usr/bin/qnot-on<br>(optional)"] -- "uses /net" --> D
```

```
[perms=0755] /usr/sbin/qnotd=qnotd
[perms=0755] /usr/sbin/qnot-agent=qnot-agent
/lib/dll/qnot-tcp.so=qnot-tcp.so
libsecpol.so.1
libssl.so.3
libcrypto.so.3
libslog2.so.1
[perms=0644] /etc/qnot.conf=qnot.conf
[uid=0 gid=0 perms=0600] /etc/qnot/node.key=node1.key
[uid=0 gid=0 perms=0644] /etc/qnot/node.crt=node1.crt
[uid=0 gid=0 perms=0644] /etc/qnot/ca.crt=ca.crt
[perms=0755] /usr/bin/qnot-on=qnot-on
```

| File | Needed on |
| --- | --- |
| `qnotd`, `qnot-tcp.so`, the four libraries of the SDP | every node. For [two links](two-links.md), `qnot-sctp.so` instead of `qnot-tcp.so` |
| `/etc/qnot.conf`, the key and the certificates | every node |
| `qnot-agent` | nodes whose files others use, and nodes that run `qnot-on` |
| `qnot-on` | nodes that start programs on others |

[Keys and certificates](certificates.md) shows how to make the key and the certificates, and
[Who may do what](configuration.md) describes `qnot.conf`. Build the files as in the
[quick start](quick-start.md#build). `cmake --install` writes them to
`install/x86_64` or `install/aarch64le`; give this directory to `mkifs` with `-r install`.

## Before qnotd starts

```mermaid
flowchart TB
    S["slogger2"] --> R["random: /dev/random"] --> N["io-sock and the network driver"] --> I["IPv4 address of the interface"] --> H["unique host name"] --> Z["right time"] --> Q["qnotd"] --> P["programs that use /net"]
```

- `slogger2` runs. `qnotd` writes its messages there, and does not start without it.
- `io-sock` runs, and the interface has an IPv4 address. Without an address `qnotd` ends
  with an error.
- The host name is set and differs from those of the other nodes. It becomes the name in
  `/net`, and the certificate contains it.
- The time is right, because certificates have dates. For nodes without a clock see
  [The clock](certificates.md#the-clock).
- `/dev/random` exists. TLS and `qnot-on` need it, and so does `io-sock`.

## In the startup script

```
/usr/sbin/qnotd -o if=vtnet0 &
waitfor /net 10
```

Use the full path, because a startup script does not search `/usr/sbin`. `/net` appears
when `qnotd` is ready. The other nodes follow within about one second.

Start `qnotd` from the startup script and not from an interactive shell. A `qnotd` in the
background of a shell cannot read the terminal of this shell, and other nodes then get
`EIO` from it.

## Network

| | Default |
| --- | --- |
| Announcements | UDP multicast, 239.255.42.1, port 7790 |
| Messages | TCP, port 7791. With `-t sctp`: SCTP, port 7791 |

All nodes are on one network segment, and a firewall lets both pass. The ports are options
of the [transport module](running-qnotd.md#options-of-the-transport-module).

## Check

```sh
ls /net                         # this node and the others
cat /net/node2/etc/hosts        # needs an entry in qnot.conf on node2
```

If a node is missing or access is refused, see [Error messages](errors.md).
`tests/lab/buildfiles/` contains a complete image for each architecture.

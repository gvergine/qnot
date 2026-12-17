# Which nodes belong together: keys and certificates

Each node has a private key and a certificate with its name. A certificate authority (CA)
of your own signs the certificates. A node accepts another one only if this CA has signed
its certificate and the certificate contains the name that the node announces. TLS 1.3 then
encrypts everything that the two nodes send to each other.

Three lines at the start of `/etc/qnot.conf` name the files:

```
tls key  /etc/qnot/node.key
tls cert /etc/qnot/node.crt
tls ca   /etc/qnot/ca.crt
```

`qnotd` does not start without them, unless the file contains the line
[`insecure`](#a-network-without-certificates).

```mermaid
flowchart TB
    CK["<b>not a node</b><br>ca.key, secret"]
    N1["<b>node1</b><br>node.key, secret<br>node.crt: node1<br>ca.crt"]
    N2["<b>node2</b><br>node.key, secret<br>node.crt: node2<br>ca.crt"]
    CK -- "signs node.crt" --> N1
    CK -- "signs node.crt" --> N2
```

| File | Content | Who may have it |
| --- | --- | --- |
| `ca.key` | Key of the CA | Nobody except you. It does not belong on a node: who has it can make a certificate for every name |
| `ca.crt` | Certificate of the CA | Everybody, equal on all nodes |
| `node.key` | Key of one node | This node only |
| `node.crt` | Certificate of one node | Everybody |

## Make the files

The program `openssl` of a Linux computer makes all files. Use a terminal **without** the
environment of the SDP, because the `openssl` of the SDP lacks its configuration file. The
option `-copy_extensions` needs OpenSSL 3.

Make the CA once:

```sh
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 3650 \
    -subj "/CN=My nodes" -addext keyUsage=critical,keyCertSign,cRLSign \
    -keyout ca.key -out ca.crt
```

Make a key and a certificate for each node:

```sh
n=node1
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
    -subj "/CN=$n" -addext "subjectAltName=DNS:$n" -keyout $n.key -out $n.csr
openssl x509 -req -in $n.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
    -days 3650 -copy_extensions copy -out $n.crt
```

- The name is that of the node in `/net`: its host name, or that of the option `-n`.
- qnot reads the name from `subjectAltName` only. The text after `-subj` is for people.
- Choose the number of days for the life of the system. Nodes refuse a certificate after its
  end.

Check the result:

```sh
openssl verify -CAfile ca.crt -verify_hostname node1 node1.crt      # node1.crt: OK
```

## Put them on a node

```
[uid=0 gid=0 perms=0600] /etc/qnot/node.key=node1.key
[uid=0 gid=0 perms=0644] /etc/qnot/node.crt=node1.crt
[uid=0 gid=0 perms=0644] /etc/qnot/ca.crt=ca.crt
```

- `qnotd` refuses a key to which the group or others have access.
- If `qnotd` starts [as its own user](security-policy.md), the key belongs to this user:
  `uid=65533 gid=65533`.
- Everybody who can read the image file can read a key in it. If all nodes use one image,
  keep the keys on a disk or partition of each node.

## How two nodes meet

```mermaid
sequenceDiagram
    participant A as node1
    participant B as node2

    A-->>B: announcement: "node1"
    Note over A,B: both sides: protocol version, TLS or insecure
    A->>B: start of the handshake
    B->>A: certificate of node2
    Note over A: CA right? name node2?<br>dates right? not revoked?
    A->>B: certificate of node1
    Note over B: CA right? name node1?<br>dates right? not revoked?
    Note over A,B: each node lists the other one in /net
    A->>B: encrypted requests and replies
```

A node appears in `/net` after this check only. A refused node does not appear, and `qnotd`
writes the reason to slog2:

```
node2 refused: certificate has expired
```

`qnotd` writes one such line per minute and node at most. The refused node tries again with
its next announcement, so it appears by itself after the correction.

Certificates show **which** node sends a request. What this node may do is a matter of the
[`node`, `allow` and `map` lines](configuration.md).

## The clock

Certificates have a first and a last day. The clock of a node must therefore be right before
`qnotd` starts.

```mermaid
flowchart TB
    C{"Does the node have a clock<br>that runs without power?"} -- yes --> R["set the time of the system<br>from it, then start qnotd"]
    C -- no --> N{"Can it get the time from<br>the network at its start?"}
    N -- yes --> W["get the time,<br>then start qnotd"]
    N -- no --> I["tls dates ignore"]
```

With the line `tls dates ignore` this node does not check any date. A certificate then
never ends on this node, and only a [list](#take-the-access-from-a-node) can take the access
from its owner. The line has no effect on the other nodes.

The dates count when two nodes meet. A session that exists goes on after the last day.

## Take the access from a node

A certificate stays valid if a node is stolen or its key was copied. A list of revoked
certificates (CRL) ends this. Create the directory of the CA once:

```sh
touch index.txt
cat > crl.cnf <<END
[ca]
default_ca = nodes
[nodes]
database = index.txt
default_md = sha256
END
```

Revoke the certificate and write the list:

```sh
openssl ca -config crl.cnf -cert ca.crt -keyfile ca.key -revoke node3.crt
openssl ca -config crl.cnf -cert ca.crt -keyfile ca.key \
    -gencrl -crldays 3650 -out nodes.crl
```

Copy `nodes.crl` to all nodes, add the line and start `qnotd` again:

```
tls crl /etc/qnot/nodes.crl
```

- `qnotd` reads the list once, at its start.
- The list has a last day too, here after 3650 days. After this day a node
  accepts nobody and `qnotd` does not start, unless the line `tls dates ignore` is there.
- Keep `index.txt`. Each new list contains the earlier certificates from it.

## Replace a certificate or the CA

A new certificate for a node needs no change on the others. Replace `node.key` and `node.crt`,
and start `qnotd` again.

The file after `tls ca` may contain several certificates, one after the other. This allows a
change of the CA in steps:

```mermaid
flowchart LR
    A["all nodes:<br>ca.crt = old + new"] --> B["each node:<br>new key and certificate"] --> C["all nodes:<br>ca.crt = new"]
```

## New keys during a session

The keys that encrypt the data are not those of the files. Two nodes agree on them when they
meet, and TLS replaces them during a session. The default is after 1 GiB or one hour,
whichever comes first, for each direction. Another rule:

```
tls rekey 256M 10m
```

The size is between 64K and 64G, and the time between 1s and 24h. The change takes place with
the next message. Who copies the traffic today and gets `node.key` later can still not read
the copy.

## A network without certificates

The line `insecure` replaces all `tls` lines:

```
insecure
```

Data are then visible, and every computer of the network can claim to be a node. Use it for
tests on a separate network only. `qnotd` prints a warning at its start. A node with
`insecure` and a node with certificates do not accept each other.

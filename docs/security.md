# Security: what is protected and what is not

qnot protects a node from users and programs of other nodes that try more than the
[configuration](configuration.md) allows. It also protects the nodes from other computers of
the network: nodes prove their names with [certificates](certificates.md), and TLS 1.3
encrypts and checks all data. It does not protect from interruption: who has access to the
network can stop the traffic.

## Boundaries

```mermaid
flowchart TB
    subgraph net["nodes of one CA"]
        direction TB
        subgraph node1
            direction LR
            P["program"] -- "1" --> Q1["qnotd"]
        end
        subgraph node2
            direction LR
            Q2["qnotd<br>few rights"] -- "3" --> A["qnot-agent<br>local user"]
            A -- "4" --> S["servers,<br>kernel"]
        end
        node1 -- "2: TLS 1.3" --> node2
    end
    X["other computers<br>of the network"] -- "no certificate" --x net
```

| Step | What is checked |
| --- | --- |
| 1 | `qnotd` takes the user and the type of the program from the kernel. A program cannot claim to be another user |
| 2 | Both nodes check the certificate and the name of the other one. The user in the request is a statement of the other node |
| 3 | The node and the user have an entry. The agent compares the path with the list |
| 4 | Mode, groups, access control lists and security policy, as for every local program |

## Protected

| Case | Why |
| --- | --- |
| Another computer takes the name of a node | It has no certificate with this name |
| Somebody reads the traffic | TLS encrypts it. A copy stays secret even if the key of a node is stolen later |
| Somebody changes, repeats or removes a part of the traffic | TLS notices it with the next data, and the session ends. Nothing of the changed data is executed |
| A node with a certificate takes the name of another node | Its certificate contains its own name only |
| A user of another node tries to read a file without the right | The local user is checked by the local system |
| Root of another node tries to be root here | Uid 0 is an ordinary user unless a `map` line says otherwise |
| A node that should only read a sensor tries to write a file | The `allow` lines and the local user of its entry |
| An error in the code that executes requests | This code has only the rights of the local user |
| An error in `qnotd` | `qnotd` has no root rights after its start. It can start processes only as the users in the file |
| A program tries to open the standard input of a `qnot-on` that belongs to others | A random number of 64 bits, valid once and for one node |

## Not protected

| Case | Consequence |
| --- | --- |
| The line `insecure` | None of the protection by TLS exists. Every computer of the network can take the name of a node, and read and forge data |
| Somebody has the key of a node | They are this node, until its certificate is [revoked](certificates.md#take-the-access-from-a-node) on all others |
| Somebody has the key of the CA | They can be every node |
| Somebody stops or holds back the traffic | If nothing arrives, the node is lost after three seconds. If only a part is held back, a call can wait until more data arrive |
| Somebody sends forged announcements | A node without a session can be kept away for as long as the attack lasts. A session after its handshake goes on. No data are disclosed |
| Somebody opens many connections without a certificate | New sessions can be [delayed](limitations.md#load). Sessions that exist go on |
| Somebody observes the traffic | The names of the nodes, and the size and time of messages, are visible |
| A node sends a false user id | It gets the local user of this id. The limit is all that its entry gives |
| A node sends very many requests | It can use its own [limits](limitations.md#load) completely |
| `devctl()` on a path with `allow r` | The server of the device decides |
| Two processes with the same local user | They have power over each other |

## The rights of qnotd

`qnotd` is the part with contact to the network. It starts as root, because it must attach
`/net`, and then becomes the user 65533. The system refuses everything else to it, except:

| Right | Limited to |
| --- | --- |
| Start processes as another user | users and groups in the file, and 65534. With `same`: all users except root |
| Set supplementary groups | groups in the file |
| Send a signal to other users | `SIGPIPE` |

The transport module starts before this change and runs a moment as root. `qnotd` accepts no
node in this time. With a [security policy](security-policy.md) `qnotd` never runs as
root. [Agents](agents.md) describes the processes in detail.

## Checklist

1. Use certificates and not `insecure`. Keep the key of the CA away from the nodes.
2. Choose the interface with `if=`, and connect no unnecessary computers to this network.
3. Create a local user for each task of another node. Use it for nothing else.
4. Give this user the rights it needs with groups or access control lists.
5. List only the necessary paths, with `allow r` if reading is enough.
6. Do not map uid 0. Use `map any same` only in a laboratory.
7. Leave out `run` if no programs have to be started.
8. With a security policy, give a type to `qnotd` and to every agent.

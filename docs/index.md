# qnot manual

qnot gives QNX 8 programs access to files and devices on other QNX 8 nodes through
the path `/net/<node>/`. QNX 7.1 offered this path with Qnet, which QNX 8 does not
include. qnot is an independent open-source project. It runs in user space and
covers a part of Qnet.

```sh
ls /net                                  # the nodes
cat /net/node2/etc/hosts                 # a file of node2
echo hello > /net/node2/dev/ser1         # a serial port of node2
qnot-on node2 pidin                      # a program on node2
```

Nodes prove their names with [certificates](certificates.md), and TLS 1.3 encrypts the
traffic. Each node decides [what the others may do](configuration.md) on it.

```{toctree}
:maxdepth: 2
:caption: Start

what-is-qnot
quick-start
```

```{toctree}
:maxdepth: 2
:caption: Using qnot

files-and-devices
events
programs
node-lost
```

```{toctree}
:maxdepth: 2
:caption: Setting up a node

image
certificates
running-qnotd
two-links
configuration
security-policy
security
recipes
```

```{toctree}
:maxdepth: 2
:caption: How it works

requests
agents
priorities
protocol
transport-module
```

```{toctree}
:maxdepth: 2
:caption: Reference

commands
limitations
errors
measurements
qnet
glossary
```

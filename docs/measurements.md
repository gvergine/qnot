# Tests

The tests of qnot run in QEMU, on x86_64 nodes with KVM and on emulated aarch64le nodes.
Times in QEMU say little about real hardware, so this manual gives none.

## Measure on your own hardware

`install/<architecture>/bin/qnot-check` measures the time of calls. Start the test server on
the other node and the measurement on this one:

```sh
qnot-testrm &                                    # on node2
qnot-check calls /net/node2/dev/qnot-test 5000   # on node1
```

## The tests

`tests/lab/lab.py` starts up to four QEMU nodes and uses their serial consoles. It needs
Python 3, QEMU, the environment of the SDP and 1 GB of memory for each node.

```mermaid
flowchart LR
    subgraph host["Linux computer"]
        L["lab.py"] -- "console" --> n1["node1"]
        L -- "console" --> n2["node2"]
        L -- "console" --> n3["node3 ..."]
        n1 --- V(["virtual network"])
        n2 --- V
        n3 --- V
        L -. "cuts and restores<br>the link" .-> V
    end
```

Build the image as in the [quick start](quick-start.md#build), then:

```sh
tests/lab/lab.py --ifs install/x86_64.ifs --check install/x86_64/bin/qnot-check
```

| Option | Meaning |
| --- | --- |
| `--quick` | Only the most important tests |
| `<name> ...` | Only these tests; together with `--quick` in addition to them |
| `--arch aarch64le` | For the other architecture |
| `--transport sctp`, `--links 2` | With `qnot-sctp.so`, and with a second network |
| `--transport-tests` | Only the tests whose result depends on the transport, for example with `--transport sctp` |
| `--cpus 0-3/4-7/8-11` | Processor cores for each node |
| `--help` | List of all tests |

A selection of the tests:

| Test | What it shows |
| --- | --- |
| `equal` | The same calls on a local path and on one of another node return the same values, `errno`, data and attributes |
| `notify`, `lost` | `select()`, `poll()`, `ionotify()`, also if the node is killed |
| `records` | Writes while the link is cut: those that were confirmed are in the file, none is executed twice |
| `links` | One of [two links](two-links.md) fails, both fail, nodes with one link among others with two |
| `identity`, `config` | Users, groups and paths of the configuration file |
| `tls` | Wrong, expired and revoked certificates, wrong keys, `insecure`, silent computers: each is refused with its message |
| `rekey` | New keys during reads and writes |
| `tamper` | A computer between two nodes changes, repeats, removes and adds data: nothing wrong is executed |
| `forged` | Announcements and connections in the name of a node, without its certificate: its sessions go on, and its power failure is still seen |
| `quiet` | Announcements do not arrive, the connections work: sessions go on, a node that is gone is lost |
| `fuzz` | Random data in announcements, connections and messages: `qnotd` goes on and needs no more memory |
| `noroot`, `policy` | `qnotd` and its agents cannot get more rights |
| `flood`, `places` | Many requests at once to a server that does not answer |
| `nomem` | Allocations of memory fail |
| `churn` | Nodes are killed and links are cut while files are copied |

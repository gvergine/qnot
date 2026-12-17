# Quick start: two QNX 8 nodes in QEMU

The repository contains a small QNX 8 image and scripts that start it in QEMU. With
them, two nodes run on one computer and see each other through `/net` without any
hardware.

```mermaid
flowchart TB
    subgraph host["Linux computer"]
        subgraph one["terminal 1: QEMU"]
            n1["node1<br>10.0.0.1"]
        end
        subgraph two["terminal 2: QEMU"]
            n2["node2<br>10.0.0.2"]
        end
        net(["virtual network<br>(multicast on this computer)"])
        n1 --- net
        n2 --- net
    end
```

## What is needed

- QNX SDP 8.0 and CMake 3.21 or later
- QEMU, with KVM for x86_64 nodes
- 1 GB of memory for each node

## Build

Load the environment of the SDP, build qnot and make the image:

```sh
git clone https://github.com/gvergine/qnot
cd qnot
source ~/qnx800/qnxsdp-env.sh
cmake --preset qnx-x86_64
cmake --build build/qnx-x86_64
cmake --install build/qnx-x86_64
mkifs -r install tests/lab/buildfiles/x86_64.ifs.build install/x86_64.ifs
```

For aarch64le, replace `x86_64` with `aarch64le`. The script to start a node is then
`run_aarch64.sh`. QEMU emulates these nodes, so they are slow.

## Make keys and a disk for each node

All nodes start the same image. Each one finds its key and its certificate on a disk of its
own:

```sh
tests/lab/certs.sh install/certs               # keys and certificates for tests
for n in 1 2; do
    cat > install/node$n.build <<END
[num_sectors=65536]
[perms=0600] /tls/node.key=install/certs/node$n.key
[perms=0644] /tls/node.crt=install/certs/node$n.crt
[perms=0644] /tls/ca.crt=install/certs/ca.crt
END
    mkqnx6fsimg install/node$n.build install/node$n.qnx6
done
```

`certs.sh` makes certificates for node1 to node4. For a system of your own, see
[Keys and certificates](certificates.md).

## Start the nodes

Start each node in its own terminal:

```sh
tests/lab/run_x86.sh 1 install/x86_64.ifs install/node1.qnx6      # terminal 1
tests/lab/run_x86.sh 2 install/x86_64.ifs install/node2.qnx6      # terminal 2
```

The number gives the node its name and address. The terminal is the serial console of the node. **Ctrl-A x** ends QEMU.

Each console shows, through `slog2info`, a message about the other node:

```
peer up: node2 (10.0.0.2)
```

## Use the other node

On node1:

```sh
ls /net                                     # node1 node2
cat /net/node2/etc/hosts                    # a file of node2
echo "hello" > /net/node2/dev/ser1          # appears in terminal 2
qnot-on node2 pidin                         # the processes of node2
```

End node2 with Ctrl-A x. After three seconds `ls /net` on node1 does not list it any
more. Start it again, and it comes back.

## A disk for directories, links and FIFOs

`/tmp` in this image is shared memory and holds only plain files. The other examples of this
manual need the disk of the node. The image mounts it read-only on `/config`. `qnotd` has
read its key at the start, so the disk can move to another place for writing, on node2:

```sh
umount /config
mount -t qnx6 /dev/hd0 /data
```

Two nodes cannot use the same disk file at the same time.

## This image is open

The file `/etc/qnot.conf` of the image lets every other node with a certificate of the same
CA do everything, also as root:

```
node *
    allow rw /
    map uid=0 to 0:0
    map any same
    run
```

This is convenient for tests and wrong for any other use. For a system of your own see [what an image needs](image.md) and
[the configuration file](configuration.md).

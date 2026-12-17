# Files and devices of other nodes

A program uses a file or a device of another QNX 8 node by putting `/net/<node>` in
front of its path. Commands and the usual C functions work as with a local path.

```mermaid
flowchart TB
    subgraph node1
        direction LR
        P["cat /net/node2/dev/ser1"] --> Q["qnotd"]
    end
    subgraph node2
        A["qnotd and qnot-agent"] -- "/dev/ser1" --> D["devc-ser8250"]
        A -- "/data/log" --> F["fs-qnx6"]
        A -- "/dev/shmem/x" --> M["procnto"]
    end
    node1 -- "network" --> node2
```

On the other node, the rest of the path leads to the same server as for a local
program: a driver, a file system or any other resource manager. A resource manager of
your own is reachable without changes.

## Files and directories

```sh
ls -l /net/node2/data
cat /net/node2/data/log
cd /net/node2/data
cp report.txt /net/node3/data/          # from node2 to node3
mkdir /net/node2/data/work
ln -s work /net/node2/data/latest
```

| Operation | Behaviour |
| --- | --- |
| Copy between two other nodes | The data pass through the node that runs `cp` |
| Rename on one node | A rename on that node |
| Rename from one node to another | Fails with `EXDEV`, as between two file systems. `mv` then copies and removes |
| Owner, mode and times | Those of the other node |
| Symbolic link | Is resolved on the node that contains it. A link to `/etc` on node2 leads to `/etc` of node2 |
| `flock()` | Works |
| `fcntl()` and `lockf()` locks | Fail with `ENOLCK` |
| `mmap()` | Fails with `ENOSYS`. A program cannot be started from `/net`; use [qnot-on](programs.md) |

One `read()` or `write()` transfers at most 1 MiB and then returns a short count.

:::{warning}
The `cp` of toybox takes a read error for the end of the file and returns 0. If the
source node is lost during a copy, the result is a short file without an error
message. Compare the sizes or checksums after a copy over the network.
:::

## Use a serial port of another QNX node

```sh
stty < /net/node2/dev/ser1               # settings of the port
stty baud=115200 < /net/node2/dev/ser1   # change the speed
echo hello > /net/node2/dev/ser1
cat /net/node2/dev/ser1
```

A program opens the port with its path and then uses `read()`, `write()`,
`tcgetattr()`, `tcsetattr()` and `select()` as before:

```c
int fd = open("/net/node2/dev/ser1", O_RDWR | O_NOCTTY);
```

The port cannot be the controlling terminal of a program on another node, so Ctrl-C
on it sends no signal and a shell on it has no job control.

The [recipes](recipes.md) contain a configuration that opens one serial port and
nothing else.

## devctl() on other nodes

`devctl()` works with every device. qnot passes the command and its data on and does not
need to know them. Data that only have a meaning on one node do not work:

- pointers, for example in a command whose data contain the address of another buffer
- file descriptors, process ids and channel ids
- physical addresses

## Simulated devices

A resource manager that simulates a device can run on a test node. The application
keeps its code, only the path of the device changes:

| | Path |
| --- | --- |
| Device on this node | `/dev/speed` |
| Simulation on node3 | `/net/node3/dev/speed` |

If the path cannot be changed in the application, a symbolic link in the path space
redirects it:

```sh
ln -sPf /net/node3/dev/speed /dev/speed
```

The article [Simulation and hardware in the
loop](https://gvergine.github.io/articles/qnot-simulation-and-hil) describes such
set-ups.

## Processes

`/net/node2/proc` contains the processes of node2:

```sh
cat /net/node2/proc/1/cmdline
```

A process id from there belongs to node2. `kill()` with this number acts on a process
of the local node. Use `qnot-on node2 kill <pid>` instead.

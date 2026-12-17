# Recipes: sensor, shared directory, serial port, laboratory

Each recipe contains the lines for `/etc/qnot.conf` on the node that **owns** the files,
and the rights that the local user needs. `qnotd` reads the file at its start, so start it
again after a change.

| Task | Recipe |
| --- | --- |
| Another node reads a sensor | [Read-only device](#a-device-that-other-nodes-can-only-read) |
| Two nodes exchange files | [Shared directory](#a-directory-for-the-exchange-of-files) |
| Another node uses a serial port | [Serial port](#one-serial-port-for-one-node) |
| A test bench with full access | [Laboratory](#a-laboratory-without-limits) |
| A script starts programs on other nodes | [Remote commands](#commands-for-one-administrator) |

The numbers of users and groups are examples. They need no entry in `/etc/passwd`.

## A device that other nodes can only read

`/dev/speed` of this node is readable for all nodes. Nothing else is.

```
node *
    allow r /dev/speed
    map any to 2001:2001
```

```sh
chmod 644 /dev/speed                     # user 2001 can read, not write
```

On another node:

```sh
cat /net/node2/dev/speed                 # works
echo 1 > /net/node2/dev/speed            # Permission denied
cat /net/node2/etc/hosts                 # Permission denied
```

A device whose `devctl()` commands change something needs its own check, because
`allow r` does not limit `devctl()`.

## A directory for the exchange of files

node1 and node3 read and write below `/data/exchange`, as different users of one group.

```
node node1
    allow rw /data/exchange
    map any to 2001:3000

node node3
    allow rw /data/exchange
    map any to 2003:3000
```

```sh
mkdir /data/exchange
chown 0:3000 /data/exchange
chmod 2770 /data/exchange                # new files get the group 3000
```

```mermaid
flowchart LR
    a["programs<br>of node1"] -- "user 2001" --> G
    b["programs<br>of node3"] -- "user 2003" --> G
    G["group 3000"] --> D["/data/exchange"]
```

A program that writes a file for others first uses a temporary name and then renames the
file. The reader then never sees half of a file:

```sh
cp result.csv /net/node2/data/exchange/result.tmp &&
mv /net/node2/data/exchange/result.tmp /net/node2/data/exchange/result.csv
```

## One serial port for one node

node1 controls a device that is connected to `/dev/ser2` of this node.

```
node node1
    allow rw /dev/ser2
    map uid=1000 to 2002:2002
```

```sh
chown 2002:2002 /dev/ser2
chmod 600 /dev/ser2
```

Only user 1000 of node1 can use the port, as `/net/node2/dev/ser2`. All settings of the
port work from there, for example `stty baud=9600 < /net/node2/dev/ser2`.

## A laboratory without limits

All nodes belong to one test bench, and nobody else is on its network.

```
node *
    allow rw /
    map uid=0 to 0:0
    map any same
    run
```

Each node is then root on this one. Use these lines for tests only, and never on a network
with other computers.

## Commands for one administrator

The user 500 of the node `console` can start programs here. No other user can.

```
node console
    map uid=500 to 2005:2005
    run
```

```sh
qnot-on node2 pidin                      # on console, as user 500
```

Without an `allow` line, `/net/node2` shows only the names in the root directory, which
`qnot-on` has to open. The commands themselves can use everything that user 2005 can
use.

The current directory of `qnot-on` must exist on the other node and be readable for user
2005. If it is not, choose one with `-d`:

```sh
qnot-on -d / node2 pidin
```

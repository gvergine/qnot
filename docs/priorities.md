# Priorities and blocks

A request of another node runs at the priority of its program. An urgent call is sent
before a long transfer and is served before less urgent calls. The option `-p` of
`qnotd` sets the limit on the serving node, by default 63.

```mermaid
flowchart TB
    subgraph node1
        direction LR
        P["program<br>priority 30"] --> Q1["qnotd:<br>order of sending"]
    end
    subgraph node2
        direction LR
        Q2["qnotd:<br>order of execution"] --> A["agent thread<br>priority 30"] --> S["server<br>priority 30"]
    end
    node1 -- "network: no priorities" --> node2
```

| Place | Effect of the priority |
| --- | --- |
| Sending | Blocks of the most urgent message first |
| Network | None. At most 32 KiB are already on the way to a node |
| Waiting requests on the other node | The most urgent one starts first |
| Execution | The thread of the agent has the priority. The server inherits it, as with a local program |
| Reply | Has the priority of the request |

```sh
on -p 8  cp /net/node2/data/big /data/      # in the background
on -p 30 cat /net/node2/dev/speed           # urgent
```

## A short message passes a long one

`qnotd` cuts messages into blocks of 16 KiB. After each block it chooses again what to send.
A message with a higher priority therefore waits for one block and not for the end of a
message of 1 MiB.

```mermaid
sequenceDiagram
    participant C as cp<br>priority 10
    participant U as urgent<br>priority 30
    participant Q as qnotd
    participant N as node2

    C->>Q: write(), 1 MiB
    Q->>N: cp, block 1
    Q->>N: cp, block 2
    U->>Q: devctl()
    Q->>N: devctl, complete
    N-->>Q: reply
    Q-->>U: result
    Q->>N: cp, block 3
    Note over Q,N: ...
    Q->>N: cp, block 65
```

Messages of the same priority take turns, one block each. A short message thus does not
wait for the end of a long one with the same priority either.

## Places on the serving node

A node executes at most 64 requests of one client node at the same time. The last 8 places
are only for a request that is more urgent than one of those that run. If 56 programs wait
for a device that does not answer, an urgent call still gets a place.

| Requests of one client node | Number |
| --- | --- |
| Run | 64, the last 8 for more urgent ones |
| Wait | 256, with at most 16 MiB of data |
| Beyond that | Fail with `EAGAIN` |

The places are counted for each client node. A node that uses all of its places does not
take those of another one. Together all nodes can use 256.

## Which values to choose

- A program that copies much data in the background: lower than the programs that need
  short answers.
- `-P`, the priority of the network threads: higher than the programs that use much
  processor time. Otherwise these programs also delay the urgent calls.
- The priority of the network driver of `io-sock` limits everything: if its threads do not
  run, nothing arrives.

`qnot-check calls` shows the effect on your own hardware, see [Tests](measurements.md#measure-on-your-own-hardware).

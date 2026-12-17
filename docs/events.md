# Waiting for events: select(), poll(), ionotify()

`select()`, `poll()` and `ionotify()` work with files of other QNX 8 nodes. One call can
wait for local files and for files of several nodes together. Programs need no
change.

```c
struct pollfd p[] = {
    { .fd = open("/dev/ser1", O_RDONLY),           .events = POLLIN },
    { .fd = open("/net/node2/dev/ser1", O_RDONLY), .events = POLLIN },
    { .fd = open("/net/node3/dev/ser1", O_RDONLY), .events = POLLIN },
};
int n = poll(p, 3, 5000);
```


## How a wakeup travels

On QNX, the server of a file notifies a program with an event. Such an event is only
valid on one node. qnot therefore uses two: one from the server to `qnot-agent`, and
one from the local `qnotd` to the program.

```mermaid
sequenceDiagram
    participant P as program
    participant Q1 as qnotd<br>(node1)
    participant A as qnot-agent<br>(node2)
    participant S as server

    P->>Q1: poll(): is there input?
    Note over Q1: keeps the event<br>of the program
    Q1->>A: the same question
    A->>S: the same question,<br>own event
    S-->>A: no
    A-->>Q1: no
    Q1-->>P: no
    Note over P: waits
    Note over S: input arrives
    S->>A: event
    A->>Q1: EVENT
    Q1->>P: event of the program
    P->>Q1: read()
```

Each wakeup costs one message on the network. Waiting itself costs nothing.

## When the node is lost

If a node is lost, its files become ready, as a file with an error does. The next call
on the file fails with `EHOSTDOWN`. A program that waits for several nodes can thus
close this file and continue with the others.

## What does not work

| | Reason | Instead |
| --- | --- | --- |
| inotify on other nodes | inotify sees only changes of the local node | `select()` on a device, or repeated `stat()` |
| `tail -f` | toybox uses inotify for it | `tail -F` |
| More waiting calls than a node accepts | [limits](limitations.md) | fail with `ENOMEM` |

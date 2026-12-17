# When a node is lost

A node counts as lost after three seconds without contact, or at once if its `qnotd`
stops or its connection breaks. Calls that wait for it fail with `EHOSTDOWN` ("Host is
down"). They never wait for ever.

```mermaid
stateDiagram-v2
    direction LR
    unknown: not in /net
    up: in /net
    [*] --> unknown
    unknown --> up: announcement<br>arrives
    up --> up: announcement, or block<br>after the handshake,<br>every second
    up --> unknown: 3 s of silence,<br>connection broken, or<br>BYE before the handshake
```

| Event | Seen by the other nodes |
| --- | --- |
| `qnotd` stops normally | at once |
| `qnotd` crashes | at once, when its connection ends, or after 3 s |
| Power failure, cable removed | after 3 s |
| One cable of [two](two-links.md) removed | not at all |
| `qnotd` starts | within about 1 s |

The options `-a` and `-l` of `qnotd` [change these times](running-qnotd.md).

## Open files

A file that was open on the lost node stays invalid, also when the node returns. Each
call on it fails with `EHOSTDOWN`. The program has to open the path again.

```mermaid
sequenceDiagram
    participant P as program
    participant Q as qnotd (node1)
    participant N as node2

    P->>Q: read()
    Q->>N: request
    Note over N: power failure
    Note over Q: 3 s without contact
    Q-->>P: EHOSTDOWN
    Note over N: starts again
    N->>Q: announcement
    P->>Q: read(), same descriptor
    Q-->>P: EHOSTDOWN
    P->>Q: open(), same path
    Q->>N: request
    N-->>P: new descriptor
```

A loop that survives the loss of a node:

```c
for (;;) {
    int fd = open("/net/node2/dev/speed", O_RDONLY);
    if (fd < 0) {               /* ENOENT: the node is not in /net */
        sleep(1);
        continue;
    }
    while ((n = read(fd, buf, sizeof buf)) > 0)
        use(buf, n);
    close(fd);                  /* EHOSTDOWN, EBADF: open again */
}
```

## Was the call executed?

`EHOSTDOWN` does not answer this question. The connection can break before the request
arrives, or after the execution and before the reply.

```mermaid
flowchart TB
    W["write()"] --> A{"request<br>arrives?"}
    A -- no --> N["not executed"]
    A -- yes --> X["executed"]
    X --> B{"reply<br>arrives?"}
    B -- yes --> OK["success"]
    B -- no --> E["EHOSTDOWN"]
    N --> E
```

| Result | What is certain |
| --- | --- |
| Success | The call was executed once |
| `EHOSTDOWN` | The call was executed once or not at all |

qnot never repeats a request, so no call is executed twice. After `EHOSTDOWN`, a program
that must know the result waits until the node is back in `/net` and reads the state
again, for example the size of the file. If the link returns quickly, the other node can
still execute the call shortly after the program has seen the error.

This concerns every call that changes something: `write()`, `rename()`, `unlink()`,
`devctl()`.

## When only the server is lost

If a driver or a file system on the other node ends and starts again, the calls on its
open files fail with `EBADF`, as on one node. The node itself stays in `/net`. The
program opens the path again.

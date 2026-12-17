# qnot and a QNX security policy

qnot works without a security policy. With one, the policy has the last word: it limits
what `qnotd` and each `qnot-agent` can reach, even if their user has more rights. A policy
also lets `qnotd` start without root and decides which programs can use `/net`.

## Types

Four types are enough for a system in which one kind of program uses another node.

```mermaid
flowchart TB
    subgraph panel["node panel"]
        direction LR
        H["user interface<br><b>hmi_t</b>"] --> Q1["qnotd<br><b>qnotd_t</b>"]
    end
    subgraph node2
        Q2["qnotd<br><b>qnotd_t</b>"] -- starts --> A["qnot-agent<br><b>agent_hmi_t</b>"]
        Q2 -- starts --> F["qnot-agent for qnot-on<br><b>qnot_fds_t</b>"]
        A --> S["servers<br><b>default</b>"]
    end
    panel <-- "network" --> node2
```

| Type | Process | Named by |
| --- | --- | --- |
| `qnotd_t` | `qnotd` | `on -T qnotd_t` |
| `hmi_t` | A program that uses `/net` | the start of this program |
| `agent_hmi_t` | `qnot-agent` that works for `hmi_t` of another node | the `map` line |
| `qnot_fds_t` | `qnot-agent` that passes the standard input and output of `qnot-on` | fixed in `qnotd` |

All names except `qnot_fds_t` are free.

## Set-up

1. Take [`examples/qnot.policy`](https://github.com/gvergine/qnot/blob/master/examples/qnot.policy)
   and adapt the users, groups and types. Its comments explain each rule.
2. Compile it together with the policy of the system:

   ```sh
   secpolcompile -o secpol.bin system.policy qnot.policy
   ```

3. Add the type of the agent to each `map` line of `/etc/qnot.conf`:

   ```
   node panel
       allow rw /
       map type=hmi_t to 2001:2001 groups 3000 type agent_hmi_t
   ```

4. Start `qnotd` with its type and directly as its user:

   ```sh
   on -T qnotd_t -u 65533:65533 qnotd -o if=vtnet0 &
   ```

## What must agree

The policy lists the users, groups and types that `qnotd` can give to an agent. They must
be those of `/etc/qnot.conf`.

```mermaid
flowchart LR
    M["qnot.conf<br>map type=hmi_t to 2001:2001<br>groups 3000 type agent_hmi_t"]
    U["policy<br>spawn_setuid:2001,65534<br>spawn_setgid:2001,65534"]
    G["policy<br>setgid:3000"]
    T["policy<br>settypeid:agent_hmi_t,qnot_fds_t"]
    M -- "2001:2001" --> U
    M -- "groups 3000" --> G
    M -- "type agent_hmi_t" --> T
```

65534 is the user of the agents for `qnot-on`. If somebody takes control of `qnotd`, this
list is what they can become.

## Rules to know

- If `qnotd` has a type, every `map` line needs one. An agent without a type would have the
  rights of `qnotd`.
- A `qnotd` with a type starts as its user. If it starts as root, it ends with "cannot
  change to user". A `qnotd` without a type starts as root and can also give types to its
  agents.
- Programs that use `/net` need a type that may connect to `qnotd`. Without a type only
  root can connect.
- An ability block needs the keyword `nonroot` if the process does not run as root.
- If the policy has no type `qnot_fds_t`, `qnot-on` does not work on a node whose
  `qnotd` has a type. Everything else works.
- Nodes exchange the names of types and not their numbers. The policies of two nodes can
  therefore differ.

## Who can use /net

By default everybody can open `/net`, if the policy allows the connection to `qnotd`. A
`mount_point` rule of the policy can give `/net` another owner, mode and access control
list. A program needs the right to search `/net` for every path below it.

## If something is refused

`secpolmonitor` from the SDP shows which rights were missing:

```sh
secpolmonitor -aprv -o /tmp/missing.txt
```

The program gets `EPERM` or `EACCES` in this case. On the node of the files the missing
right usually belongs to the type of the agent, and on the node of the program to the
type of the program.

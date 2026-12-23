# Agents, topics and the arm

## Topics

A topic is a named ring of fixed-size records in shared memory (`<emuru/topic.h>`). There are two kinds, because sensing and acting need different guarantees.

**Streams** carry what the robot senses. One program maps the ring writable, readers map it read-only, and authority is checked once, when the mapping is made. After that a message costs a few memory writes. The reader looks at the publisher's bytes in place, so `topic bench` reports the same 100 ns or so for a 64-byte record and for a 1 MiB one: nothing is copied. (Filling the megabyte is the publisher's own work and is not in that number.)

**Commands** move things. They are never writable from user space. Every command enters the kernel, which holds it inside the device's envelope *and* the sender's:

- `min`, `max`: position, per axis
- `rate`: how much each axis may change per second
- `hz`: how often a command may come
- `lease`: how long one counts, in milliseconds

When a lease runs out, or its holder exits, crashes or is revoked, the kernel publishes a hold record. The holder does not have to cooperate. Limits are integers (millionths), so there is no NaN to slip past a comparison.

`mode=clamp` brings a command inside and delivers it, `refuse` drops it, and `shadow` sends it to `<topic>.shadow` instead of the actuator, to watch what an agent *would* do.

## Agents

An agent is a principal made from a text file ([`data/agents/cell.agent`](../data/agents/cell.agent)). What the file does not name is refused. What the sponsor could not do is refused too.

```sh
armd &                                # the arm: a 1 kHz control loop
agent start agents/cell.agent &       # an MCP server on port 7700, as that agent
agent list                            # state and counters
agent revoke cell                     # stop its actuators, then its processes
```

Checks sit where authority is acquired (open, spawn, connect, map), so ordinary programs pay one null-pointer test and an agent's data path pays nothing. Actuator commands are the deliberate exception.

## Asking for more

An agent may propose one line of grant and a reason (`ask_human` over MCP). Then:

1. The kernel keeps the request. Nothing is widened.
2. The desktop, the only program that can draw over every window, shows what the agent has, what it asks for and why.
3. The answer must quote the line that was shown, so the request cannot be swapped while someone is reading it.
4. Allowing adds exactly that line. `agent allow NAME` and `agent refuse NAME` do the same from a shell.

## Connecting an agent

```sh
python3 tools/emuru_vm.py --gl --display sdl --keep --forward 7700:7700
```

`mcpd` prints its token at start, or takes it from `AGENT_TOKEN`. It is an MCP server over HTTP at `http://127.0.0.1:7700/`; send the token as `Authorization: Bearer …`. There is no TLS, so keep the port on a trusted link.

## Next to ROS 2

ROS 2 is an ecosystem, with drivers, planners and years of field use that Emuru does not have. The difference is where a limit lives. In ROS 2, access control (SROS 2) decides which node may publish on a topic; what a permitted node may say is up to the nodes. Here the operating system also bounds the content and the timing of a command, and it does the stopping.

# Working on Emuru

## Build and run

```bash
./x.sh build      # about half a minute once Rust has compiled its core
./x.sh desktop    # needs KVM and VirGL
```

You need `clang`, `lld`, `llvm`, a nightly Rust with `rust-src`, `python3` with `numpy`, `Pillow` and `fonttools`, `ffmpeg`, `mtools`, and QEMU.

## Before a change goes in

```bash
./x.sh test                  # the kernel suite
tools/test_agents.py         # an agent, attacked from outside
tools/test_desktop.py        # a person overruling an agent
(cd kernel && cargo fmt --check)
```

If you touched something fast, run `bench` inside Emuru before and after, alternating the two kernels, and give the median and the worst one per cent.

## How things are done here

- **Authority is given, never assumed.** A new privileged operation takes a capability. No check on who the user is, and no flag that skips it.
- **Check once, where something is acquired.** Data paths should not pay for it again. Commands to actuators are the exception.
- **Limits belong in the kernel.** If a program could ignore a rule, it is not a rule.
- **No compatibility shims.** When an interface improves, everything that used the old one moves.
- **Claim what was measured**, and say where.

## Reporting a way around the limits

That is the most useful report there is. Include the agent file, what it managed to do, and the output of `tools/test_agents.py`.

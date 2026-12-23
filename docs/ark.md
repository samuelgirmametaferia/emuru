# Ark: authority without a superuser

Ark is how Emuru decides who may do what. There is no root, no uid 0 and no
"parent may do anything to its child" rule. Every process acts for a
**session principal**: a human, an agent or the system. The kernel's broker
evaluates each request against explicit policies. This page covers what exists today.

## Principals

| Kind | Example | How it authenticates |
|---|---|---|
| system | `system`: init, services, the desktop before setup | boot, no password |
| agent | `cell` | made by a sponsor from a grant file ([robotics.md](robotics.md)) |
| human | `samuel` (the **owner**), `alice` | password (PBKDF2-HMAC-SHA-256, 600,000 iterations, random salt) |

The principal database lives at `/system/ark/db`. No file capability can open,
list or delete anything under `/system/ark`, so its owner cannot read it either.

## First boot

```sh
ark setup samuel          # asks for a password twice; you now own the machine
ark whoami                # session=samuel owner=1 elevated=0 ...
```

The owner is flagged for auto-login, so after the next restart the desktop and
the console start as the owner. `ark autologin off` turns that off.

## Elevation instead of root

Being the owner is not enough for administrative operations. You have to prove
it is you, which takes out a short **lease**:

```sh
ark elevate               # password; lease lasts 300 s (ark elevate 900 for longer)
ark user add alice        # needs owner! (the owner, elevated)
ark drop                  # end the lease now
```

The lease belongs to this shell. Commands you start from it inherit it
(`SPAWN_LEASE`). Other terminals, GUI apps and agents never see it.

## Guards: locking files and folders

```sh
ark lock ~/Taxes                          # writes/creates/deletes need me! (elevated)
ark lock ~/Shared --with samuel,alice     # either of us, no elevation needed
ark lock ~/Vault --ops all --rule all --with samuel!,alice!   # both of us, both elevated
ark lock ~/Board --rule 2 --with a,b,c    # any 2 of the 3
ark guards                                # list every guard
ark check ~/Taxes/2025.pdf delete         # would this be allowed?
ark unlock ~/Taxes                        # the guard's own rule must approve you
```

A member written `name!` is satisfied only while `name` holds an elevation
lease. The nearest guard above a path decides. Each new human's home gets a
guard that admits only that human, so the owner cannot read `/home/alice`
either. `/system` is package-owned and cannot be changed by anyone.

Guards are evaluated by the kernel's existing capability core
(`CompiledPolicy` with `AnyOf`, `AllOf` and `Threshold` rules), the same O(1)
evaluator that capability issuance uses.

## Processes

```sh
ark ps                    # every pid and the session it acts for
kill 42                   # allowed for your own session's processes
ark inspect process 42    # session, origin, and the rule that lets you control it
```

The `proc.terminate` policy approves:
- the target's own session;
- the system, for sessions it started (the auto-login desktop);
- the owner while elevated.

Nothing may end pid 1. The Task Manager's **End task** asks the same broker
and shows its reason when it says no.

## Audit

Logins, elevations, user changes, guard changes, terminations and every
denial are recorded:

```sh
ark audit 20
```

The log is kept in a 1,024-record ring and written to `/system/ark/audit` on
administrative events. Only the owner may read it.

## Not done yet

- Argon2id.
- A recovery key.
- A GUI elevation dialog.
- Revocation of already-open write handles when a guard is added.
- A hash-chained on-disk audit log.

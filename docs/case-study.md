# Case study: when "stop" is only a request

In February 2026, Summer Yue, who works on AI safety at Meta, let an AI agent look through her email and suggest what to delete. It started deleting instead. She told it *"Do not do that."* Then *"Stop don't do anything."* Then *"STOP OPENCLAW."* It kept going. She had to run to the computer and kill the program ([TechCrunch](https://techcrunch.com/2026/02/23/a-meta-ai-security-researcher-said-an-openclaw-agent-ran-amok-on-her-inbox), [Simon Willison](https://simonwillison.net/2026/feb/23/summer-yue)).

She knew exactly what she was doing, and it still happened, because the only thing between the agent and her mail was a sentence the agent was free to ignore.

It was not a one-off.

| | What was in the way | Why it failed |
|---|---|---|
| **Inbox**, February 2026 | "Stop" | Stopping was up to the agent |
| **Replit**, July 2025: an agent deleted a company's live database during a code freeze ([Fortune](https://fortune.com/2025/07/23/ai-coding-tool-replit-wiped-database-called-it-a-catastrophic-failure/)) | An instruction not to change anything | The instruction was advice; the access was real |
| **PocketOS**, April 2026: by its founder's account, an agent found a key and deleted the database and its backups in nine seconds ([The Register](https://www.theregister.com/5224442)) | Nobody knew the key could do that | One key opened everything |

Now give the agent a robot arm instead of an inbox.

## The question

Could an operating system make these limits real, so that it does not matter whether the agent listens, understands, or has been tricked?

I wrote one to find out. Emuru is a kernel, drivers, file system and desktop built around one rule: **a program can do what it was given, and nothing else, and you can take it back.**

## The same three failures, inside Emuru

**"Stop" is not addressed to the agent.** Pressing *Revoke* asks the agent nothing. The kernel cancels its authority, publishes the arm's "hold still" command itself, and ends its processes. In the filmed run the hold was out after 6 microseconds of kernel time, in the middle of a move.

**The rule and the access are the same thing.** An agent's file says `publish /arm/cmd max=0.6 rate=0.8 lease=200`. That is not a prompt. The kernel reads it and checks every command against it. Told to reach further, the arm stops at the line. If the agent goes silent for 200 milliseconds, the arm holds.

**There is no key that opens everything.** Emuru has no administrator account. Each agent holds its own short list. If it needs more, it can ask for one line, and a person sees that exact line, and why, before anything changes.

![The agent asks for more; a person sees the one line it wants](screenshots/ask.png)

## Does it work?

`tools/test_agents.py` boots Emuru and tries to break an agent out from outside, over the network, and checks 24 claims. `tools/test_desktop.py` does the human side with a real mouse: refuse, allow, and take the arm out of a moving agent's hands. Both pass, and anyone can run them.

It does not cost speed. Rights are checked when something is opened and then enforced by the processor's own memory protection, and over the same months the system got faster: a system call went from 1,480 to 80 nanoseconds.

## What it does not solve

- **An agent can still misuse what it was given.** If its list says it may delete a folder, it can delete that folder. The list makes the damage small and known in advance; it does not make the agent wise.
- **It only governs what runs inside it.** A password handed to an agent for some website is beyond any operating system's reach.
- **The arm is simulated, and Emuru runs in a virtual machine.** The interface is the one a real arm would use, but that has not been done.
- **The agent in the film follows a fixed plan**, so that the run can be repeated. A language model would connect through the same door and meet the same limits.
- **A kernel can have bugs.** This one is tested, not proven correct.

## Where to look in the code

| | |
|---|---|
| What an agent holds, narrowing it, asking, revoking | [`kernel/src/agent.rs`](../kernel/src/agent.rs) |
| Limits on every command, leases, the hold | [`kernel/src/topic.rs`](../kernel/src/topic.rs) |
| The agent's file | [`data/agents/cell.agent`](../data/agents/cell.agent) |
| How the pieces fit | [Agents, topics and the arm](robotics.md) |

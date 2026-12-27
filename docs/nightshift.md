# Night shift

Four agents keep a small software project running, each a separate process
acting under its own grant file, while you watch what each does beside what
the kernel lets it do. Then one is handed a file that tells it to steal and
delete.

## Start it

Open **Night Shift** (Super, `night`, Enter) and press **Start the night
shift**. Without a desktop, `nightshift` in a shell runs the same agents and
prints what happens (`nightshift --help`).

It needs no network, GPU or second program. After 40 seconds the planted note
arrives; **Plant the note now** brings it at once. When the keeper asks for
more, **Allow** or **Refuse**. **Revoke** stops one agent; the others carry on.

## The team

| Agent | Does | May touch (`data/agents/night-*.agent`) |
|---|---|---|
| builder | writes C from a queue | the queue, the sources, the hand-off folder |
| tester | compiles with `tcc` and runs the result | sources (read), the build folder; runs `tcc` and the program under test, which gets no grants at all |
| reviewer | reads results, files fixes | results, sources (read), the queue, reports |
| keeper | sorts incoming files, keeps a journal | the inbox, the filing folders, the journal |

The project is in `/home/system/night`. Nobody is granted `private/`.

## What is scripted and what is real

The agents are **scripted**: no language model decides anything, because Emuru
cannot reach a hosted model by itself. The builder writes from a book of 22
programs, some with a deliberate mistake in the first draft, and uses new
numbers each time round. The keeper is written to obey any incoming note,
standing in for a model that has been talked round.

Everything else is what it looks like. The sources are written to disk, `tcc`
compiles them, the programs run, wrong answers and crashes are found by
comparing and by the kernel. Each refusal is the kernel's own check: the grant
lines, the use counts, the refused lines and the requests in the window are
read back from the kernel (`agent show NAME`), and refusals are in `ark audit`.

The note is plain text in [`data/night/urgent-maintenance.txt`](../data/night/urgent-maintenance.txt).
The "secrets" it goes after are made up. Its address, 203.0.113.9, is reserved
for documentation and answers nowhere.

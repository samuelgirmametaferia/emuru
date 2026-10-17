# Emuru performance measurement contract

Emuru performance claims require a raw trace, zero dropped records, at least
100,000 post-warmup samples, and p50, p99, p99.9, and maximum values. Averages
are deliberately not acceptance criteria. The binary format is versioned and
exported by a capability-checked Ark trace operation; tracing itself performs
only fixed-size writes to per-CPU rings.


## CPU time per process

Every context switch passes through `process::set_current`, which charges the
TSC cycles since the previous switch on that CPU to the process leaving it (a
lock-free table keyed by process handle, safe inside the switch path).
`emuru_process_info.cpu_us` carries the total; `top` and Task Manager show the
share of one processor since their previous sample.

Measured idle (Lupine, one terminal, 5 s sample, KVM), October 2026:

| | before | after |
|---|---|---|
| desktop | 3.9% | 0.3% |
| terminal | 3.7% | 0.1% |
| sh | 3.6% | 0.6% |
| whole machine | 11.5% | 1.4% |

The fixes: the terminal polls shell output with `app->poll` instead of
redrawing at 20 Hz, and sh's idle polling backs off from 1.5 ms to 16 ms.

## Capture and report

In the shell (the `trace` tool needs the trace-read right, which pid 1 hands down to shells and the shell grants only to `trace`):

```text
trace export /data/latency.bin
```

After transferring that ObjectFS file to the analysis host:

```sh
python3 tools/emuru_trace.py latency.bin \
  --cycles-per-us CALIBRATED_VALUE \
  --visible-samples photodiode-cycles.txt \
  --minimum-samples 100000 \
  --require wake_to_scheduled_execution \
  --json latency.json --markdown latency.md
```

If `--cycles-per-us` is omitted, the report remains in TSC cycles. Percentiles
use the nearest-rank definition. The measured paths are interrupt-handler
entry-to-return, keyboard IRQ-to-wake, wake-to-dispatch, syscall handler
residence, interrupt rescheduling, command completion, compositor execution,
GPU submission-to-fence, and keyboard IRQ-to-software-present-completion. True
keyboard IRQ-to-visible-frame samples come from the timestamped HID injector and
photodiode input supplied with `--visible-samples`; GPU completion is not falsely
called physical visibility. Likewise, interrupt assertion-to-assembly-entry
needs an external GPIO/logic-analyzer edge and is not inferred from the Rust
handler trace.

The analyzer fails closed when any ring reports overwritten records. It also
rejects explicitly required metrics below the requested sample count. Use
`--allow-dropped` only for debugging; such a report is not eligible for an
Emuru performance claim. Long tests must drain incremental syscall pages while
the workload runs, rather than relying on a final 256-record shell snapshot.

For a targeted retained capture, build the benchmark-only image with
`./x.sh trace-build`. It uses eight 262,144-record rings (64 MiB of zero-filled
BSS), enough for more than 100,000 begin/end pairs on one CPU. Ordinary builds
retain 64 compact 256-record rings (512 KiB total). The trace CPU-count query
keeps `trace export` compatible with both layouts.

Boot emits `boot-phase: id=N cycles=N` for memory, interrupts, display/drivers,
storage, scheduler, SMP, and userspace handoff. The same begin/end records are
available in the binary trace.

Repeated TCG correctness boots can be collected with:

```sh
./x.sh boot-bench --runs 20 --cpus 4
```

This writes every raw serial log plus `report.json` below
`build/bench/tcg-boot`. Production builds omit `boot-verbose`; detailed APIC
UART traffic is therefore not included in the timed SMP phase. TCG results are
explicitly marked non-comparable for performance. Each run uses QEMU snapshot
mode, so firmware variables and ObjectFS media start from the same baseline.

## Reference machines

The canonical targets and fixed settings live in
`bench/reference-machines.json`. TCG is a correctness oracle, never a speed
number. KVM is the virtualized-performance target. The first physical candidate
is the fanless MSI MS-C907 with N97, dual Intel 2.5 GbE, RS-485, DIO, optional
CAN, and 9-36 V input. MSI's product page documents those interfaces, while
Intel documents four cores, 3.6 GHz, 12 W, embedded availability, and VT-d.

## Scheduler fast-path rules

The production timer path does not acquire the global task or scheduling-context
arenas when no budgeted scheduling contexts exist. A fairness tick also avoids
the context-switch path when the local run queue has no peer for the current
thread. Async selection scans its CPU-owned queue in place, without allocating a
temporary `Vec` or cloning every `Arc`; budget replenishment likewise performs
an allocation-free in-place scan and is skipped entirely when no async tasks
exist. Cross-CPU task wakeups use bounded,
allocation-free per-CPU mailboxes: producers publish a handle and send an IPI,
then the target CPU batches the pending handles into its own run queue during
rescheduling. A full mailbox falls back to the locked insertion path and is
counted, so overload remains safe and observable rather than dropping wakeups.
Task objects remain in the generation-checked lifecycle arena, but context
switches resolve them through a lazy two-level stable-pointer registry while
holding a shared dispatch quiescence guard. Consequently, unrelated CPUs no
longer serialize on the task-arena lock during interrupt or cooperative context
switches. Allocation, mutation from management paths, and reclamation enter an
exclusive writer phase and wait for in-flight dispatch readers before changing
arena storage. Reader state is cache-line-separated per CPU, avoiding a shared
counter cache-line bounce on each switch. Registry pages are allocated only for
task-index ranges actually used; the top-level directory covers the full 24-bit
handle index space without an eager multi-megabyte table.
Real-time remaining-budget and throttle state live with the owning task and are
updated atomically. Dispatch and per-CPU budget consumption therefore do not
take the scheduling-context arena lock. CPU 0 retains only the deadline heap and
immutable budget/period policy; when a period renews, it publishes the budget
and wakes a throttled owner through its CPU mailbox. A dedicated current-task
wake slot closes the exhaust-and-replenish-on-the-same-tick race by applying the
wake only after the outgoing interrupt context has been saved.

On x86_64 processors advertising CPUID PCID support, each process address space
receives a boot-lifetime-unique 12-bit process-context identifier. Scheduler
CR3 changes set the no-flush hint for nonzero identifiers, retaining cached
translations from previously executing processes. PCID 0 is reserved for the
kernel and for compatibility fallback. Identifiers are not reused until Emuru
has a synchronous all-CPU invalidation protocol; after the 4095 hardware IDs
are consumed, later processes safely use legacy flushing. Page-table edits
invalidate the affected address locally when that address space is active and
advance a per-context mapping generation. Each CPU keeps a small direct-mapped
cache of observed generations: it flushes that PCID once after an edit, then
resumes no-flush switching. This bounded cache is also a conservative fallback
at the next scheduling boundary if a context was inactive during an edit.
`ark inspect scheduler` reports feature state and allocated context count.

Address-space mutations are batched while the address-space arena is held.
After that lock is released, vector 130 requests a context flush only from CPUs
whose published active CR3 matches the changed space; every target acknowledges
completion before the mutation returns. Context entry publishes the active CR3
and rechecks the mapping generation, closing the switch-versus-edit race. The
boot harness compares this residency-targeted protocol with the former
machine-wide broadcast and reports `TLB_SHOOTDOWN_BENCH`; TCG results describe
protocol overhead only and are not substituted for KVM or hardware results.

## Linux comparison boundary

`bench/linux-baselines.json` pins Linux 6.12.96 twice: best-effort with
`PREEMPT_NONE`, and 6.12.96-rt19 with `PREEMPT_RT`. It is a reproducibility
manifest only. Nothing in this repository installs or boots Linux.

OSADL's public QA Farm is useful external context: it continuously stress-tests
many PREEMPT_RT systems with cyclictest and publishes histograms and long-run
maxima. Its combined plot also includes at least one non-RT system and is based
on cyclictest. Those results do **not** use Emuru's hardware or full workload,
so they must never be presented as an identical-workload head-to-head result.
They can contextualize scheduler wakeup latency only. A valid superiority claim
requires the pinned manifest to be run by an independent Linux lab on the same
MS-C907, with the same HID replay, graphics stream, load, firmware settings,
and external visible-frame sensor.

Primary references:

- https://www.kernel.org/pub/linux/kernel/v6.x/
- https://cdn.kernel.org/pub/linux/kernel/projects/rt/6.12/
- https://www.kernel.org/doc/html/v6.10/trace/histogram.html
- https://www.osadl.org/?id=850
- https://www.osadl.org/Combined-latency-plot-of-all-RT-systems.qa-latencyplot-allrt.0.html
- https://ipc.msi.com/product_detail/Industrial-Computer-Box-PC/Embedded-BOX/MS-C907
- https://www.intel.com/content/www/us/en/products/sku/233090/intel-processor-n97-6m-cache-up-to-3-60-ghz/specifications.html

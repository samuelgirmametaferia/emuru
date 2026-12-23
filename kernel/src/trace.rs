//! Allocation-free per-CPU timestamp trace rings.

use core::sync::atomic::{AtomicU64, Ordering};

#[cfg(not(feature = "trace-long"))]
pub const CAPACITY: usize = 256;
#[cfg(not(feature = "trace-long"))]
pub const CPUS: usize = 64;
#[cfg(feature = "trace-long")]
pub const CAPACITY: usize = 262_144;
#[cfg(feature = "trace-long")]
pub const CPUS: usize = 8;

#[repr(u16)]
#[derive(Clone, Copy)]
pub enum Event {
    KernelEntry = 1,
    MemoryReady = 2,
    InterruptsReady = 3,
    SchedulerReady = 4,
    ApInitSent = 5,
    ApTrampoline = 6,
    ApOnline = 7,
    SmpReady = 8,
    UserspaceStart = 9,
    KeyboardIrq = 10,
    InputDelivered = 11,
    GlyphFrameQueued = 12,
    GlyphFrameVisible = 13,
    TaskWake = 14,
    TaskSwitch = 15,
    DeadlineMiss = 16,
    BootPhaseBegin = 17,
    BootPhaseEnd = 18,
    InterruptEnter = 19,
    InterruptExit = 20,
    SyscallEnter = 21,
    SyscallExit = 22,
    ContextSwitchBegin = 23,
    ContextSwitchEnd = 24,
    CommandBegin = 25,
    CommandEnd = 26,
    CompositorBegin = 27,
    CompositorEnd = 28,
    GpuSubmit = 29,
    GpuFence = 30,
    InputTaskWake = 31,
}

#[repr(u64)]
#[derive(Clone, Copy)]
pub enum BootPhase {
    Memory = 1,
    Interrupts = 2,
    DisplayAndDrivers = 3,
    Storage = 4,
    Scheduler = 5,
    Smp = 6,
    Userspace = 7,
}

struct Slot {
    sequence: AtomicU64,
    tsc: AtomicU64,
    event_and_cpu: AtomicU64,
    value: AtomicU64,
}

impl Slot {
    const fn new() -> Self {
        Self {
            // Encode sequence N as N+1 so untouched rings remain zero-filled
            // BSS, including the benchmark-only long rings.
            sequence: AtomicU64::new(0),
            tsc: AtomicU64::new(0),
            event_and_cpu: AtomicU64::new(0),
            value: AtomicU64::new(0),
        }
    }
}

struct Ring {
    next: AtomicU64,
    slots: [Slot; CAPACITY],
}

impl Ring {
    const fn new() -> Self {
        Self {
            next: AtomicU64::new(0),
            slots: [const { Slot::new() }; CAPACITY],
        }
    }
}

static RINGS: [Ring; CPUS] = [const { Ring::new() }; CPUS];
static LAST_KEYBOARD_TSC: AtomicU64 = AtomicU64::new(0);
static DELIVERED_INPUT_TSC: AtomicU64 = AtomicU64::new(0);
static TRACKED_FRAME: AtomicU64 = AtomicU64::new(0);
static TRACKED_INPUT_TSC: AtomicU64 = AtomicU64::new(0);
static INPUT_VISIBLE_LAST: AtomicU64 = AtomicU64::new(0);
static INPUT_VISIBLE_MAX: AtomicU64 = AtomicU64::new(0);
static INPUT_VISIBLE_TOTAL: AtomicU64 = AtomicU64::new(0);
static INPUT_VISIBLE_SAMPLES: AtomicU64 = AtomicU64::new(0);
static BOOT_PHASE_START: [AtomicU64; 8] = [const { AtomicU64::new(0) }; 8];

#[inline(always)]
pub fn record(event: Event, value: u64) {
    let cpu = crate::scheduler::percpu::try_cpu_id()
        .unwrap_or(0)
        .min(CPUS - 1);
    let ring = &RINGS[cpu];
    let sequence = ring.next.fetch_add(1, Ordering::Relaxed);
    let slot = &ring.slots[sequence as usize % CAPACITY];
    slot.tsc
        .store(crate::scheduler::executor::read_tsc(), Ordering::Relaxed);
    slot.value.store(value, Ordering::Relaxed);
    slot.event_and_cpu
        .store(((cpu as u64) << 32) | event as u64, Ordering::Relaxed);
    slot.sequence
        .store(sequence.wrapping_add(1), Ordering::Release);
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Record {
    pub sequence: u64,
    pub tsc: u64,
    pub event: u16,
    pub cpu: u16,
    pub reserved: u32,
    pub value: u64,
}

pub const EXPORT_VERSION: u16 = 1;
pub const EXPORT_SNAPSHOT: u8 = 1;
pub const EXPORT_MARK_BEGIN: u8 = 2;
pub const EXPORT_MARK_END: u8 = 3;
pub const EXPORT_CPU_COUNT: u8 = 4;
pub const MAX_EXPORT_RECORDS: usize = 64;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ExportHeader {
    pub version: u16,
    pub record_size: u16,
    pub cpu: u16,
    pub reserved: u16,
    /// Last sequence consumed, or u64::MAX to start at the oldest retained record.
    pub after_sequence: u64,
    pub next_sequence: u64,
    pub count: u32,
    pub dropped: u32,
}

/// Copies a stable snapshot into caller-owned memory; never allocates or locks.
pub fn snapshot(cpu: usize, output: &mut [Record]) -> usize {
    let Some(ring) = RINGS.get(cpu) else {
        return 0;
    };
    let end = ring.next.load(Ordering::Acquire);
    let start = end.saturating_sub(CAPACITY as u64);
    let count = core::cmp::min(output.len(), (end - start) as usize);
    let first = end.saturating_sub(count as u64);
    let mut written = 0;
    for sequence in first..end {
        let slot = &ring.slots[sequence as usize % CAPACITY];
        if slot.sequence.load(Ordering::Acquire) != sequence.wrapping_add(1) {
            continue;
        }
        let packed = slot.event_and_cpu.load(Ordering::Relaxed);
        let record = Record {
            sequence,
            tsc: slot.tsc.load(Ordering::Relaxed),
            event: packed as u16,
            cpu: (packed >> 32) as u16,
            reserved: 0,
            value: slot.value.load(Ordering::Relaxed),
        };
        if slot.sequence.load(Ordering::Acquire) != sequence.wrapping_add(1) {
            continue;
        }
        output[written] = record;
        written += 1;
    }
    written
}

/// Incremental, overwrite-aware export for the binary trace ABI.
pub fn snapshot_since(cpu: usize, after: u64, output: &mut [Record]) -> (usize, u64, u64) {
    let Some(ring) = RINGS.get(cpu) else {
        return (0, after, 0);
    };
    let end = ring.next.load(Ordering::Acquire);
    let oldest = end.saturating_sub(CAPACITY as u64);
    let requested = if after == u64::MAX {
        0
    } else {
        after.saturating_add(1)
    };
    let first = requested.max(oldest);
    let dropped = first.saturating_sub(requested);
    let count = core::cmp::min(output.len(), end.saturating_sub(first) as usize);
    let mut written = 0;
    for sequence in first..first.saturating_add(count as u64) {
        let slot = &ring.slots[sequence as usize % CAPACITY];
        if slot.sequence.load(Ordering::Acquire) != sequence.wrapping_add(1) {
            continue;
        }
        let packed = slot.event_and_cpu.load(Ordering::Relaxed);
        let record = Record {
            sequence,
            tsc: slot.tsc.load(Ordering::Relaxed),
            event: packed as u16,
            cpu: (packed >> 32) as u16,
            reserved: 0,
            value: slot.value.load(Ordering::Relaxed),
        };
        if slot.sequence.load(Ordering::Acquire) != sequence.wrapping_add(1) {
            continue;
        }
        output[written] = record;
        written += 1;
    }
    let next = if written == 0 {
        after
    } else {
        first + written as u64 - 1
    };
    (written, next, dropped)
}

#[inline]
pub fn phase_begin(phase: BootPhase) {
    BOOT_PHASE_START[phase as usize]
        .store(crate::scheduler::executor::read_tsc(), Ordering::Release);
    record(Event::BootPhaseBegin, phase as u64);
}
#[inline]
pub fn phase_end(phase: BootPhase) {
    record(Event::BootPhaseEnd, phase as u64);
    let cycles = crate::scheduler::executor::read_tsc()
        .saturating_sub(BOOT_PHASE_START[phase as usize].load(Ordering::Acquire));
    crate::serial_log!("boot-phase: id={} cycles={}", phase as u64, cycles);
}

pub struct PairGuard {
    end: Event,
    value: u64,
}
impl PairGuard {
    #[inline(always)]
    pub fn new(begin: Event, end: Event, value: u64) -> Self {
        record(begin, value);
        Self { end, value }
    }
}
impl Drop for PairGuard {
    #[inline(always)]
    fn drop(&mut self) {
        record(self.end, self.value);
    }
}

pub fn keyboard_irq(scancode: u8) {
    let now = crate::scheduler::executor::read_tsc();
    LAST_KEYBOARD_TSC.store(now, Ordering::Release);
    record(Event::KeyboardIrq, scancode as u64);
}

pub fn input_delivered(count: usize) {
    let timestamp = LAST_KEYBOARD_TSC.load(Ordering::Acquire);
    if timestamp != 0 {
        DELIVERED_INPUT_TSC.store(timestamp, Ordering::Release);
    }
    record(Event::InputDelivered, count as u64);
}

pub fn glyph_frame_queued(frame_id: u64) {
    let input = DELIVERED_INPUT_TSC.swap(0, Ordering::AcqRel);
    if input != 0 {
        TRACKED_INPUT_TSC.store(input, Ordering::Release);
        TRACKED_FRAME.store(frame_id, Ordering::Release);
        record(Event::GlyphFrameQueued, frame_id);
    }
}

pub fn frame_visible(frame_id: u64) {
    if TRACKED_FRAME.load(Ordering::Acquire) != frame_id {
        return;
    }
    let started = TRACKED_INPUT_TSC.swap(0, Ordering::AcqRel);
    if started == 0 {
        return;
    }
    TRACKED_FRAME.store(0, Ordering::Release);
    let cycles = crate::scheduler::executor::read_tsc().saturating_sub(started);
    INPUT_VISIBLE_LAST.store(cycles, Ordering::Release);
    INPUT_VISIBLE_MAX.fetch_max(cycles, Ordering::AcqRel);
    INPUT_VISIBLE_TOTAL.fetch_add(cycles, Ordering::AcqRel);
    INPUT_VISIBLE_SAMPLES.fetch_add(1, Ordering::AcqRel);
    record(Event::GlyphFrameVisible, cycles);
}

#[derive(Clone, Copy, Default)]
pub struct InputLatencyStats {
    pub samples: u64,
    pub last_cycles: u64,
    pub max_cycles: u64,
    pub total_cycles: u64,
}

pub fn input_latency_stats() -> InputLatencyStats {
    InputLatencyStats {
        samples: INPUT_VISIBLE_SAMPLES.load(Ordering::Acquire),
        last_cycles: INPUT_VISIBLE_LAST.load(Ordering::Acquire),
        max_cycles: INPUT_VISIBLE_MAX.load(Ordering::Acquire),
        total_cycles: INPUT_VISIBLE_TOTAL.load(Ordering::Acquire),
    }
}

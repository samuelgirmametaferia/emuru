//! Bounded, allocation-free mailboxes for cross-CPU task wakeups.
//!
//! Producers publish task handles into the target CPU's mailbox and then send
//! a reschedule IPI. Only the target CPU drains those handles into its run
//! queue. This keeps the common remote-wake path from taking a foreign runqueue
//! lock while retaining a safe, explicitly counted overflow fallback.

use crate::objects::EmuruHandle;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};

use super::percpu::MAX_CPUS;

pub const CAPACITY: usize = 64;
// XOR encoding reserves zero for an empty slot while keeping the entire static
// mailbox table in zero-filled BSS instead of adding 128 KiB to the image.
const EMPTY: u64 = 0;

#[inline]
const fn encode(task: EmuruHandle) -> u64 {
    task.as_u64() ^ u64::MAX
}

#[inline]
const fn decode(raw: u64) -> EmuruHandle {
    EmuruHandle::from_raw(raw ^ u64::MAX)
}

#[repr(align(64))]
struct RemoteWakeQueue {
    current_task: AtomicU64,
    slots: [AtomicU64; CAPACITY],
    producer_cursor: AtomicUsize,
    pending: AtomicBool,
}

impl RemoteWakeQueue {
    const fn new() -> Self {
        Self {
            current_task: AtomicU64::new(EMPTY),
            slots: [const { AtomicU64::new(EMPTY) }; CAPACITY],
            producer_cursor: AtomicUsize::new(0),
            pending: AtomicBool::new(false),
        }
    }

    fn push(&self, task: EmuruHandle) -> bool {
        if !task.is_valid() {
            return false;
        }

        let start = self.producer_cursor.fetch_add(1, Ordering::Relaxed);
        for offset in 0..CAPACITY {
            let slot = &self.slots[(start.wrapping_add(offset)) % CAPACITY];
            if slot
                .compare_exchange(EMPTY, encode(task), Ordering::Release, Ordering::Relaxed)
                .is_ok()
            {
                // Clearing happens before a consumer scan. A producer racing
                // that scan therefore leaves this set for a subsequent pass.
                self.pending.store(true, Ordering::Release);
                return true;
            }
        }
        false
    }

    fn drain(&self, mut consume: impl FnMut(EmuruHandle)) -> usize {
        let current = self.current_task.swap(EMPTY, Ordering::AcqRel);
        if !self.pending.swap(false, Ordering::AcqRel) && current == EMPTY {
            return 0;
        }

        let mut drained = 0;
        if current != EMPTY {
            consume(decode(current));
            drained += 1;
        }
        for slot in &self.slots {
            let raw = slot.swap(EMPTY, Ordering::AcqRel);
            if raw != EMPTY {
                consume(decode(raw));
                drained += 1;
            }
        }
        drained
    }

    fn reset(&self) {
        self.current_task.store(EMPTY, Ordering::Relaxed);
        for slot in &self.slots {
            slot.store(EMPTY, Ordering::Relaxed);
        }
        self.producer_cursor.store(0, Ordering::Relaxed);
        self.pending.store(false, Ordering::Release);
    }
}

static QUEUES: [RemoteWakeQueue; MAX_CPUS] = [const { RemoteWakeQueue::new() }; MAX_CPUS];
static OVERFLOWS: AtomicU64 = AtomicU64::new(0);

/// Publishes a handle for the target CPU. Returns false when its bounded
/// mailbox is full, allowing the caller to use the locked fallback path.
#[inline]
pub fn push(cpu_id: usize, task: EmuruHandle) -> bool {
    let Some(queue) = QUEUES.get(cpu_id) else {
        return false;
    };
    if queue.push(task) {
        true
    } else {
        OVERFLOWS.fetch_add(1, Ordering::Relaxed);
        false
    }
}

/// Publishes the target CPU's currently executing task into a dedicated slot.
/// Draining it after the outgoing save prevents a racing wake from suppressing
/// context capture.
pub fn push_current(cpu_id: usize, task: EmuruHandle) -> bool {
    if !task.is_valid() {
        return false;
    }
    let Some(queue) = QUEUES.get(cpu_id) else {
        return false;
    };
    let encoded = encode(task);
    match queue
        .current_task
        .compare_exchange(EMPTY, encoded, Ordering::Release, Ordering::Acquire)
    {
        Ok(_) => true,
        Err(existing) if existing == encoded => true,
        Err(_) => {
            OVERFLOWS.fetch_add(1, Ordering::Relaxed);
            false
        }
    }
}

/// Drains at most `CAPACITY` handles. This must only be called by the CPU that
/// owns the selected mailbox.
#[inline]
pub fn drain(cpu_id: usize, consume: impl FnMut(EmuruHandle)) -> usize {
    QUEUES.get(cpu_id).map_or(0, |queue| queue.drain(consume))
}

/// Something was sent to this CPU that it has not picked up yet.
#[inline]
pub fn pending(cpu_id: usize) -> bool {
    QUEUES
        .get(cpu_id)
        .is_some_and(|queue| queue.pending.load(Ordering::Acquire))
}

pub fn overflow_count() -> u64 {
    OVERFLOWS.load(Ordering::Acquire)
}

/// Used only while scheduler execution is stopped during the test-to-production
/// runtime transition.
pub fn reset_all() {
    for queue in &QUEUES {
        queue.reset();
    }
    OVERFLOWS.store(0, Ordering::Release);
}

#[cfg(feature = "boot-tests")]
pub fn self_test() {
    reset_all();
    for index in 0..CAPACITY {
        assert!(push(1, EmuruHandle::new(index as u32, 1, 1)));
    }
    assert!(!push(1, EmuruHandle::new(CAPACITY as u32, 1, 1)));
    assert_eq!(overflow_count(), 1);

    let mut seen = [false; CAPACITY];
    let drained = drain(1, |task| {
        let index = task.index() as usize;
        assert!(index < CAPACITY && !seen[index]);
        seen[index] = true;
    });
    assert_eq!(drained, CAPACITY);
    assert!(seen.iter().all(|entry| *entry));
    assert_eq!(drain(1, |_| {}), 0);
    let current = EmuruHandle::new(CAPACITY as u32 + 1, 1, 1);
    assert!(push_current(1, current));
    let mut observed = EmuruHandle::INVALID;
    assert_eq!(drain(1, |task| observed = task), 1);
    assert_eq!(observed, current);
    reset_all();
}

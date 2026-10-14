//! Timed waits and wake queues for ring-3 services.
//!
//! A task blocks with a deadline and optionally on an [`EventQueue`]. Whichever
//! source fires first wakes it; a per-wait token makes the other source a no-op,
//! so a stale timer can never wake the task out of an unrelated later wait
//! (process wait, pipe read, ...). Callers treat every wake as "re-check", so a
//! lost wake only costs at most the bounded timeout.

use crate::objects::{CpuContext, EmuruHandle};
use crate::sync::IrqSafeSpinlock;
use alloc::collections::BTreeMap;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU64, Ordering};

/// Longest single block. Waits longer than this return early and userspace
/// loops, which bounds the cost of any lost wakeup.
pub const MAX_BLOCK_US: u64 = 50_000;

struct Sleeper {
    deadline: u64,
    task: EmuruHandle,
    token: u64,
}

static SLEEPERS: IrqSafeSpinlock<Vec<Sleeper>> = IrqSafeSpinlock::new(Vec::new());
static ACTIVE: IrqSafeSpinlock<BTreeMap<u64, u64>> = IrqSafeSpinlock::new(BTreeMap::new());
static NEXT_TOKEN: AtomicU64 = AtomicU64::new(1);
static NEAREST_DEADLINE: AtomicU64 = AtomicU64::new(u64::MAX);

/// Monotonic microseconds since boot (TSC based).
pub fn now_us() -> u64 {
    crate::scheduler::executor::read_tsc() / crate::scheduler::cycles_per_us().max(1)
}

/// A set of tasks waiting for "something changed" notifications.
pub struct EventQueue {
    waiters: IrqSafeSpinlock<Vec<(EmuruHandle, u64)>>,
}

impl EventQueue {
    pub const fn new() -> Self {
        Self {
            waiters: IrqSafeSpinlock::new(Vec::new()),
        }
    }

    /// Wakes every task currently parked on this queue.
    pub fn wake_all(&self) {
        let waiters = core::mem::take(&mut *self.waiters.lock());
        // The syscall result of a wake is always 0 ("nothing delivered yet"):
        // the blocked call never copied anything out, so the caller must
        // re-poll. Returning a positive value here made apps re-handle the
        // previous event (duplicated keystrokes).
        for (task, token) in waiters {
            wake_if_current(task, token, 0);
        }
    }

    pub fn has_waiters(&self) -> bool {
        !self.waiters.lock().is_empty()
    }
}

fn wake_if_current(task: EmuruHandle, token: u64, result: u64) {
    let current = {
        let mut active = ACTIVE.lock();
        match active.get(&task.as_u64()) {
            Some(&value) if value == token => {
                active.remove(&task.as_u64());
                true
            }
            _ => false,
        }
    };
    if current {
        unsafe { crate::scheduler::wake_task_with_result(task, result) };
    }
}

/// Parks the calling task until `queue` is signalled or `timeout_us` elapses.
/// The syscall returns 0 either way; callers re-poll after waking.
///
/// # Safety
/// Must be called from a syscall with `ctx_ptr` being the live syscall frame.
pub unsafe fn block(ctx_ptr: *mut CpuContext, queue: Option<&EventQueue>, timeout_us: u64) {
    let cpu = crate::scheduler::percpu::cpu_id();
    let Some(task) = crate::scheduler::percpu::current_task(cpu) else {
        (*ctx_ptr).rax = 0;
        return;
    };
    let timeout = timeout_us.clamp(1, MAX_BLOCK_US);
    let token = NEXT_TOKEN.fetch_add(1, Ordering::Relaxed);
    let deadline = now_us().saturating_add(timeout);
    ACTIVE.lock().insert(task.as_u64(), token);
    if let Some(queue) = queue {
        queue.waiters.lock().push((task, token));
    }
    SLEEPERS.lock().push(Sleeper {
        deadline,
        task,
        token,
    });
    NEAREST_DEADLINE.fetch_min(deadline, Ordering::AcqRel);
    (*ctx_ptr).rax = 0;
    if crate::scheduler::block_current_from_context(cpu, ctx_ptr).is_err() {
        ACTIVE.lock().remove(&task.as_u64());
    }
}

/// Called from every CPU's timer interrupt. Cheap when nothing is due.
pub fn on_tick() {
    let now = now_us();
    if NEAREST_DEADLINE.load(Ordering::Acquire) > now {
        return;
    }
    let Some(mut sleepers) = SLEEPERS.try_lock() else {
        return;
    };
    let mut due: Vec<(EmuruHandle, u64)> = Vec::new();
    let mut nearest = u64::MAX;
    sleepers.retain(|sleeper| {
        if sleeper.deadline <= now {
            due.push((sleeper.task, sleeper.token));
            false
        } else {
            nearest = nearest.min(sleeper.deadline);
            true
        }
    });
    NEAREST_DEADLINE.store(nearest, Ordering::Release);
    drop(sleepers);
    for (task, token) in due {
        wake_if_current(task, token, 0);
    }
}

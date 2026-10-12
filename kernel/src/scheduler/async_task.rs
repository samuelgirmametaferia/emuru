// src/scheduler/async_task.rs

use crate::scheduler::mutex::Mutex;
use alloc::boxed::Box;
use alloc::sync::Arc;
use core::future::Future;
use core::pin::Pin;
use core::sync::atomic::{AtomicU8, AtomicU64, Ordering};

/// State of an asynchronous task.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum AsyncTaskState {
    Ready = 0,
    Running = 1,
    Pending = 2,
    Finished = 3,
    Blocked = 4, // Throttled due to budget exhaustion
}

/// An asynchronous kernel task managed by the work-stealing EEVDF scheduler.
///
/// Per-task scheduling fields are stored as atomics to allow the scheduler
/// selection and replenishment paths to observe and update them without
/// holding a per-task lock. This avoids the previous inconsistent lock
/// ordering between queue locks and per-task accounting locks which could
/// deadlock under contention.
pub struct AsyncTask {
    /// The wrapped future execution block.
    pub future: Mutex<Pin<Box<dyn Future<Output = ()> + Send + Sync>>>,
    /// Thread scheduling/execution state.
    pub state: AtomicU8,
    /// EEVDF weight / shares (default = 1024).
    pub weight: u32,

    /// EEVDF virtual runtime (atomic)
    pub vruntime: AtomicU64,
    /// EEVDF virtual deadline (atomic)
    pub virtual_deadline: AtomicU64,
    /// Remaining budget in TSC cycles (atomic)
    pub remaining_cycles: AtomicU64,
    /// Timestamp of last replenish (atomic)
    pub last_replenish: AtomicU64,

    /// Time budget in microseconds.
    pub budget: u64,
    /// Scheduling period in microseconds.
    pub period: u64,
    /// The ID of the CPU core this task last ran on (for cache affinity & routing).
    pub last_cpu: AtomicU8,
}

impl AsyncTask {
    /// Creates a new async task wrapping a Future.
    pub fn new<F>(
        future: F,
        weight: u32,
        budget_us: u64,
        period_us: u64,
        initial_cpu: u8,
    ) -> Arc<Self>
    where
        F: Future<Output = ()> + Send + Sync + 'static,
    {
        // Enforce minimum weight of 1 to prevent division by zero in EEVDF math
        let effective_weight = weight.max(1);

        // Use calibrated cycles-per-microsecond value from scheduler (boot-calibrated)
        let cycles_per_us = crate::scheduler::cycles_per_us();
        let budget_cycles = budget_us * cycles_per_us;

        // Calculate initial EEVDF virtual deadline:
        // Vd = Ve (0) + (budget * 1024) / weight
        let initial_deadline = (budget_cycles * 1024) / (effective_weight as u64);

        Arc::new(Self {
            future: Mutex::new(Box::pin(future)),
            state: AtomicU8::new(AsyncTaskState::Ready as u8),
            weight: effective_weight,
            vruntime: AtomicU64::new(0),
            virtual_deadline: AtomicU64::new(initial_deadline),
            remaining_cycles: AtomicU64::new(budget_cycles),
            last_replenish: AtomicU64::new(0),
            budget: budget_us,
            period: period_us,
            last_cpu: AtomicU8::new(initial_cpu),
        })
    }
}

impl alloc::task::Wake for AsyncTask {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        let old_state = self
            .state
            .swap(AsyncTaskState::Ready as u8, Ordering::SeqCst);

        // Pending and throttled tasks retain exactly one residence in their
        // CPU queue. Waking changes eligibility and nudges that CPU; cloning
        // the Arc into the queue here would create duplicate executions.
        if old_state == AsyncTaskState::Pending as u8
            || old_state == AsyncTaskState::Blocked as u8
        {
            let cpu = self.last_cpu.load(Ordering::Relaxed) as usize;
            if cpu != crate::scheduler::percpu::cpu_id()
                && crate::scheduler::percpu::is_cpu_online(cpu)
            {
                unsafe {
                    crate::interrupts::apic::send_fixed_ipi(
                        crate::scheduler::percpu::get_apic_id(cpu) as u8,
                        129,
                    );
                }
            }
        }
    }
}

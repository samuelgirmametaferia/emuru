// src/scheduler/context.rs

use crate::objects::EmuruHandle;
use crate::objects::EmuruObject;

/// Unique compile-time Type ID for a Scheduling Context.
pub const TYPE_ID_SCHED_CTX: u16 = 0x0301;

/// Scheduling Context Object.
///
/// Manages CPU time budget and period allocations for threads/tasks to provide
/// temporal isolation and real-time guarantees, matching the seL4 MCS scheduling model.
#[derive(Debug, Clone, Copy)]
pub struct SchedContextObject {
    /// CPU execution time budget in microseconds per period.
    pub budget: u64,
    /// Repetition period in microseconds.
    pub period: u64,
    /// Timestamp (e.g. in system ticks or microseconds) of the last replenishment.
    pub last_replenish: u64,
    /// Weight/shares for EEVDF / Proportional Share scheduling.
    pub weight: u32,
    /// Virtual runtime (vruntime) tracking for fair-share EEVDF algorithm.
    pub vruntime: u64,
    /// Virtual deadline for the EEVDF algorithm.
    pub virtual_deadline: u64,
    /// Marks whether the object is actively valid in the arena.
    pub active: bool,
    /// Direct backlink to the bound task. This removes the former all-contexts
    /// by all-tasks scan from the timer interrupt path.
    pub owner: Option<EmuruHandle>,
}

impl SchedContextObject {
    /// Initializes a new scheduling context.
    #[inline(always)]
    pub const fn new(budget: u64, period: u64) -> Self {
        Self {
            budget,
            period,
            last_replenish: 0,
            weight: 1024, // Default weight (nice 0 / base share)
            vruntime: 0,
            virtual_deadline: 0,
            active: true,
            owner: None,
        }
    }

    /// Initializes a scheduling context with custom weight.
    #[inline(always)]
    pub const fn new_weighted(budget: u64, period: u64, weight: u32) -> Self {
        Self {
            budget,
            period,
            last_replenish: 0,
            weight: if weight > 1 { weight } else { 1 }, // Prevent zero-weight divide error
            vruntime: 0,
            virtual_deadline: 0,
            active: true,
            owner: None,
        }
    }

    /// Updates virtual runtime and deadline based on elapsed execution and current weight.
    #[inline(always)]
    pub fn update_vruntime(&mut self, elapsed: u64, quantum: u64) {
        let w = (self.weight as u64).max(1);
        let vruntime_delta = (elapsed.saturating_mul(1024)) / w;
        self.vruntime = self.vruntime.saturating_add(vruntime_delta);

        let deadline_delta = (quantum.saturating_mul(1024)) / w;
        self.virtual_deadline = self.vruntime.saturating_add(deadline_delta);
    }
}

impl EmuruObject for SchedContextObject {
    const TYPE_ID: u16 = TYPE_ID_SCHED_CTX;

    /// Destroys the scheduling context.
    fn destroy(&mut self) {
        self.active = false;
        self.budget = 0;
        self.period = 0;
        self.last_replenish = 0;
        self.weight = 0;
        self.vruntime = 0;
        self.virtual_deadline = 0;
        self.owner = None;
    }
}

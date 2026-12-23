use crate::objects::EmuruObject;
use crate::scheduler::waitqueue::WaitQueue;
use crate::sync::IrqSafeSpinlock;
use core::sync::atomic::{AtomicU64, Ordering};

pub const TYPE_ID_WAIT_SET: u16 = 0x0504;

/// A bounded capability target for waiting on one or more signal bits. Sources
/// publish bits; waiters retry their mask after wake, avoiding per-wait heap
/// allocation and permitting spurious wakeups without lost events.
pub struct WaitSetObject {
    signals: AtomicU64,
    sequence: AtomicU64,
    waiters: IrqSafeSpinlock<WaitQueue>,
}

impl core::fmt::Debug for WaitSetObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("WaitSetObject")
            .field("signals", &self.signals.load(Ordering::Relaxed))
            .field("sequence", &self.sequence.load(Ordering::Relaxed))
            .finish()
    }
}

impl WaitSetObject {
    pub const fn new() -> Self {
        Self {
            signals: AtomicU64::new(0),
            sequence: AtomicU64::new(1),
            waiters: IrqSafeSpinlock::new(WaitQueue::new()),
        }
    }

    pub fn poll(&self, mask: u64, consume: bool) -> u64 {
        let ready = self.signals.load(Ordering::Acquire) & mask;
        if consume && ready != 0 {
            self.signals.fetch_and(!ready, Ordering::AcqRel);
        }
        ready
    }

    pub fn signal(&self, bits: u64) -> u64 {
        self.signals.fetch_or(bits, Ordering::AcqRel);
        let sequence = self.sequence.fetch_add(1, Ordering::Release) + 1;
        let mut waiters = self.waiters.lock();
        while let Some(task) = unsafe { waiters.dequeue() } {
            unsafe {
                crate::scheduler::wake_task(task);
            }
        }
        sequence
    }

    pub unsafe fn park_current(&self, mask: u64, ctx_ptr: *mut crate::objects::CpuContext) -> bool {
        let cpu = crate::scheduler::percpu::cpu_id();
        let Some(task) = crate::scheduler::percpu::current_task(cpu) else {
            return false;
        };
        let mut waiters = self.waiters.lock();
        if self.poll(mask, false) != 0 {
            return false;
        }
        (*ctx_ptr).rax = 0;
        waiters.enqueue(task);
        drop(waiters);
        crate::scheduler::reschedule_from_interrupt(cpu, ctx_ptr);
        true
    }
}

impl EmuruObject for WaitSetObject {
    const TYPE_ID: u16 = TYPE_ID_WAIT_SET;
    fn destroy(&mut self) {
        self.signals.store(0, Ordering::Release);
        self.sequence.fetch_add(1, Ordering::AcqRel);
    }
}

use crate::objects::{CpuContext, EmuruHandle};
use alloc::vec;
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, AtomicU16, AtomicU32, AtomicU64, Ordering};

/// xAPIC exposes an 8-bit destination ID. x2APIC support can widen this table
/// later without changing the logical CPU interface.
pub const MAX_CPUS: usize = 256;
const INVALID_CPU_ID: u16 = u16::MAX;
const NO_TASK: u64 = EmuruHandle::INVALID.as_u64();
const IDLE_STACK_SIZE: usize = 16 * 1024;

/// Cache-line aligned CPU-local scheduler state. Frequently accessed fields are
/// atomic, avoiding a spinlock and interrupt toggle on every current-task or
/// IRQ-nesting query.
#[repr(C, align(64))]
pub struct PerCpu {
    cpu_id: usize,
    apic_id: AtomicU32,
    current_task: AtomicU64,
    idle_task: AtomicU64,
    irq_nesting: AtomicU32,
    online: AtomicBool,
    idle_context: UnsafeCell<CpuContext>,
    idle_stack_base: AtomicU64,
}

unsafe impl Sync for PerCpu {}

impl PerCpu {
    pub const fn new(cpu_id: usize) -> Self {
        Self {
            cpu_id,
            apic_id: AtomicU32::new(0),
            current_task: AtomicU64::new(NO_TASK),
            idle_task: AtomicU64::new(NO_TASK),
            irq_nesting: AtomicU32::new(0),
            online: AtomicBool::new(false),
            idle_context: UnsafeCell::new(CpuContext {
                r15: 0,
                r14: 0,
                r13: 0,
                r12: 0,
                r11: 0,
                r10: 0,
                r9: 0,
                r8: 0,
                rbp: 0,
                rdi: 0,
                rsi: 0,
                rdx: 0,
                rcx: 0,
                rbx: 0,
                rax: 0,
                error_code: 0,
                rip: 0,
                cs: 0x08,
                rflags: 0x202,
                rsp: 0,
                ss: 0x10,
            }),
            idle_stack_base: AtomicU64::new(0),
        }
    }
}

static PER_CPU_TABLE: [PerCpu; MAX_CPUS] = {
    let mut table = [const { PerCpu::new(0) }; MAX_CPUS];
    let mut i = 0;
    while i < MAX_CPUS {
        table[i] = PerCpu::new(i);
        i += 1;
    }
    table
};

static APIC_TO_LOGICAL_CPU: [AtomicU16; 256] = [const { AtomicU16::new(INVALID_CPU_ID) }; 256];

#[inline]
fn encode_task(task: Option<EmuruHandle>) -> u64 {
    task.map_or(NO_TASK, EmuruHandle::as_u64)
}

#[inline]
fn decode_task(raw: u64) -> Option<EmuruHandle> {
    (raw != NO_TASK).then(|| EmuruHandle::from_raw(raw))
}

pub unsafe fn init_cpu(cpu_id: usize, apic_id: u32, idle_task: Option<EmuruHandle>) {
    let Some(cpu) = PER_CPU_TABLE.get(cpu_id) else {
        return;
    };
    cpu.apic_id.store(apic_id, Ordering::Relaxed);
    cpu.idle_task
        .store(encode_task(idle_task), Ordering::Relaxed);
    cpu.current_task
        .store(encode_task(idle_task), Ordering::Relaxed);
    cpu.irq_nesting.store(0, Ordering::Relaxed);

    let context = &mut *cpu.idle_context.get();
    let stack = vec![0u8; IDLE_STACK_SIZE].into_boxed_slice();
    let stack_base = alloc::boxed::Box::into_raw(stack) as *mut u8 as u64;
    cpu.idle_stack_base.store(stack_base, Ordering::Release);
    context.rsp = stack_base + IDLE_STACK_SIZE as u64;
    context.rip = crate::scheduler::idle_loop as *const () as u64;
    context.rflags = 0x202;
    context.cs = 0x08;
    context.ss = 0x10;

    if let Some(slot) = APIC_TO_LOGICAL_CPU.get(apic_id as usize) {
        slot.store(cpu_id as u16, Ordering::Release);
    }
    cpu.online.store(true, Ordering::Release);
}

#[inline]
pub fn cpu_id() -> usize {
    let result = core::arch::x86_64::__cpuid(1);
    let apic_id = ((result.ebx >> 24) & 0xff) as usize;
    let logical = APIC_TO_LOGICAL_CPU[apic_id].load(Ordering::Acquire);
    if logical == INVALID_CPU_ID {
        0
    } else {
        logical as usize
    }
}

/// Non-panicking CPU lookup for early boot tracing before the BSP table exists.
pub fn try_cpu_id() -> Option<usize> {
    let result = core::arch::x86_64::__cpuid(1);
    let apic_id = ((result.ebx >> 24) & 0xff) as usize;
    let logical = APIC_TO_LOGICAL_CPU[apic_id].load(Ordering::Acquire);
    (logical != INVALID_CPU_ID).then_some(logical as usize)
}

#[inline]
pub fn current_task(cpu_id: usize) -> Option<EmuruHandle> {
    PER_CPU_TABLE
        .get(cpu_id)
        .and_then(|cpu| decode_task(cpu.current_task.load(Ordering::Acquire)))
}

/// A terminated thread's kernel stack (and address space) stays in use by the
/// CPU that dispatched away from it until that CPU's final `iretq`: the exit
/// syscall and kill paths rewrite the context *on the dying stack* and return
/// through it. `DEPARTING[cpu]` names that thread until the CPU provably left
/// it, which is its next kernel entry (interrupts stay masked from the switch
/// to the `iretq`). Reaping waits on this instead of freeing a live stack.
static DEPARTING: [AtomicU64; MAX_CPUS] = [const { AtomicU64::new(NO_TASK) }; MAX_CPUS];
static DEPARTING_COUNT: AtomicU32 = AtomicU32::new(0);

pub fn set_departing(cpu_id: usize, task: EmuruHandle) {
    if let Some(slot) = DEPARTING.get(cpu_id) {
        if slot.swap(task.as_u64(), Ordering::AcqRel) == NO_TASK {
            DEPARTING_COUNT.fetch_add(1, Ordering::AcqRel);
        }
    }
}

/// Called at kernel entry (syscall, timer, reschedule IPI). One atomic load on
/// the fast path; the CPU lookup happens only while some departure is pending.
#[inline]
pub fn note_kernel_entry() {
    if DEPARTING_COUNT.load(Ordering::Acquire) == 0 {
        return;
    }
    let cpu = cpu_id();
    let Some(slot) = DEPARTING.get(cpu) else { return };
    let departing = slot.load(Ordering::Acquire);
    // Still executing the dying thread (e.g. a timer tick inside its exit
    // syscall): the stack is live, keep the mark.
    if departing == NO_TASK || current_task(cpu).map(|task| task.as_u64()) == Some(departing) {
        return;
    }
    if slot.compare_exchange(departing, NO_TASK, Ordering::AcqRel, Ordering::Acquire).is_ok() {
        DEPARTING_COUNT.fetch_sub(1, Ordering::AcqRel);
    }
}

/// True while some CPU may still be executing on `task`'s kernel stack.
pub fn is_departing(task: EmuruHandle) -> bool {
    DEPARTING_COUNT.load(Ordering::Acquire) != 0
        && DEPARTING
            .iter()
            .any(|slot| slot.load(Ordering::Acquire) == task.as_u64())
}

#[inline]
pub fn set_current_task(cpu_id: usize, task: Option<EmuruHandle>) {
    if let Some(cpu) = PER_CPU_TABLE.get(cpu_id) {
        cpu.current_task.store(encode_task(task), Ordering::Release);
    }
}

#[inline]
pub fn get_apic_id(cpu_id: usize) -> u32 {
    PER_CPU_TABLE
        .get(cpu_id)
        .map_or(0, |cpu| cpu.apic_id.load(Ordering::Relaxed))
}

#[inline]
pub fn enter_irq(cpu_id: usize) {
    if let Some(cpu) = PER_CPU_TABLE.get(cpu_id) {
        cpu.irq_nesting.fetch_add(1, Ordering::Relaxed);
    }
}

#[inline]
pub fn exit_irq(cpu_id: usize) {
    if let Some(cpu) = PER_CPU_TABLE.get(cpu_id) {
        let _ = cpu
            .irq_nesting
            .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |value| {
                Some(value.saturating_sub(1))
            });
    }
}

#[inline]
pub fn in_interrupt(cpu_id: usize) -> bool {
    PER_CPU_TABLE
        .get(cpu_id)
        .is_some_and(|cpu| cpu.irq_nesting.load(Ordering::Relaxed) != 0)
}

#[inline]
pub fn is_cpu_online(cpu_id: usize) -> bool {
    PER_CPU_TABLE
        .get(cpu_id)
        .is_some_and(|cpu| cpu.online.load(Ordering::Acquire))
}

/// Save slot for the context a CPU leaves when it first dispatches a thread
/// (its boot or worker path). It is only ever written, never resumed: idle is
/// always entered through a fresh [`idle_frame`].
pub unsafe fn idle_context_ptr(cpu_id: usize) -> *mut CpuContext {
    PER_CPU_TABLE
        .get(cpu_id)
        .unwrap_or(&PER_CPU_TABLE[0])
        .idle_context
        .get()
}

/// A freshly built frame that starts `idle_entry` (the deferred-work worker
/// loop, which halts when there is nothing to do) at the top of this CPU's own
/// idle stack. Built by value: no shared memory can be observed half-written
/// by an interrupt, and no saved RSP can point into a since-freed stack.
pub fn idle_frame(cpu_id: usize) -> CpuContext {
    let cpu = PER_CPU_TABLE.get(cpu_id).unwrap_or(&PER_CPU_TABLE[0]);
    let mut frame: CpuContext = unsafe { core::mem::zeroed() };
    // Entered as if by `call`: RSP is 8 off 16-byte alignment, as the Win64
    // ABI expects at a function's first instruction.
    frame.rsp = cpu.idle_stack_base.load(Ordering::Acquire) + IDLE_STACK_SIZE as u64 - 8;
    frame.rip = crate::scheduler::idle_entry as *const () as u64;
    frame.rflags = 0x202;
    frame.cs = 0x08;
    frame.ss = 0x10;
    frame
}

pub fn logical_id(cpu_id: usize) -> Option<usize> {
    PER_CPU_TABLE.get(cpu_id).map(|cpu| cpu.cpu_id)
}

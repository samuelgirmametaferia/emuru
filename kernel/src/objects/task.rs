// src/objects/task.rs

use crate::objects::EmuruObject;
use alloc::alloc::{alloc_zeroed, dealloc};
use core::alloc::Layout;
use core::fmt;
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

// ============================================================================
// Constants & Type IDs
// ============================================================================

/// Unique compile-time Type ID for a Task / Execution Context.
pub const TYPE_ID_TASK: u16 = 0x0300;

// ============================================================================
// Execution State
// ============================================================================

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum TaskState {
    /// Slot is allocated but context is not yet primed.
    Uninitialized = 0,
    /// Task is ready to be scheduled on a CPU.
    Ready = 1,
    /// Task is currently executing on a CPU.
    Running = 2,
    /// Task is waiting on a hardware interrupt, IPC, or timer.
    Blocked = 3,
    /// Task has finished executing and is waiting for slab reclamation.
    Terminated = 4,
}

/// Real-time work is always ordered ahead of best-effort work. Within each
/// class, a lower numeric priority wins and equal priorities are round-robin.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum SchedulingClass {
    RealTime = 0,
    BestEffort = 1,
}

// ============================================================================
// Hardware CPU Context
// ============================================================================

/// The exact hardware register state saved during an interrupt or context switch.
///
/// `#[repr(C)]` guarantees the struct layout matches the assembly push order
/// exactly, allowing the interrupt handler to cast the stack pointer directly
/// to a `&mut CpuContext`.
#[derive(Clone, Copy, Default)]
#[repr(C)]
pub struct CpuContext {
    // Callee-saved & General Purpose Registers (pushed manually by ISR wrapper)
    pub r15: u64,
    pub r14: u64,
    pub r13: u64,
    pub r12: u64,
    pub r11: u64,
    pub r10: u64,
    pub r9: u64,
    pub r8: u64,
    pub rbp: u64,
    pub rdi: u64,
    pub rsi: u64,
    pub rdx: u64,
    pub rcx: u64,
    pub rbx: u64,
    pub rax: u64,

    // Hardware frame (pushed automatically by the CPU upon interrupt)
    pub error_code: u64, // Or dummy value if interrupt doesn't have one
    pub rip: u64,
    pub cs: u64,
    pub rflags: u64,
    pub rsp: u64,
    pub ss: u64,
}

impl fmt::Debug for CpuContext {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "Context {{ RIP: 0x{:016X}, RSP: 0x{:016X}, RFLAGS: 0x{:08X} }}",
            self.rip, self.rsp, self.rflags
        )
    }
}

// ============================================================================
// Task Object
// ============================================================================

#[repr(C)]
pub struct FpuState {
    ptr: *mut u8,
    size: usize,
    xsave_mask: u64,
}

/// Privileged stack owned by one schedulable task. Keeping ownership beside
/// the saved context makes task reclamation deterministic and prevents a
/// process manager from freeing a stack while an interrupt return still names
/// it.
pub struct KernelStack {
    ptr: *mut u8,
    size: usize,
}

unsafe impl Send for KernelStack {}
unsafe impl Sync for KernelStack {}

impl fmt::Debug for KernelStack {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("KernelStack")
            .field("size", &self.size)
            .finish()
    }
}

impl KernelStack {
    pub fn new(size: usize) -> Result<Self, &'static str> {
        if size < 16 * 1024 || !size.is_power_of_two() {
            return Err("task: invalid kernel stack size");
        }
        let layout = Layout::from_size_align(size, 16).map_err(|_| "task: invalid stack layout")?;
        let ptr = unsafe { alloc_zeroed(layout) };
        if ptr.is_null() {
            return Err("task: kernel stack allocation failed");
        }
        Ok(Self { ptr, size })
    }

    pub fn top(&self) -> u64 {
        self.ptr as u64 + self.size as u64
    }
}

impl Drop for KernelStack {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            let layout = Layout::from_size_align(self.size, 16).expect("invalid kernel stack");
            unsafe { dealloc(self.ptr, layout) };
            self.ptr = core::ptr::null_mut();
        }
    }
}

unsafe impl Send for FpuState {}
unsafe impl Sync for FpuState {}

impl fmt::Debug for FpuState {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("FpuState")
            .field("size", &self.size)
            .field("xsave_mask", &self.xsave_mask)
            .finish()
    }
}

impl FpuState {
    pub fn new() -> Self {
        let (size, xsave_mask) = crate::scheduler::extended_state_layout();
        let size = size.max(512);
        let layout = Layout::from_size_align(size, 64).expect("invalid extended-state layout");
        let ptr = unsafe { alloc_zeroed(layout) };
        if ptr.is_null() {
            panic!("failed to allocate task extended-state area");
        }
        unsafe {
            // Architectural reset state for the legacy x87/SSE portion.
            (ptr as *mut u16).write(0x037f);
            (ptr.add(24) as *mut u32).write(0x1f80);
        }
        Self {
            ptr,
            size,
            xsave_mask,
        }
    }

    #[inline]
    pub fn as_ptr(&self) -> *const u8 {
        self.ptr
    }

    #[inline]
    pub fn as_mut_ptr(&mut self) -> *mut u8 {
        self.ptr
    }

    #[inline]
    pub fn xsave_mask(&self) -> u64 {
        self.xsave_mask
    }
}

impl Default for FpuState {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for FpuState {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            let layout =
                Layout::from_size_align(self.size, 64).expect("invalid extended-state layout");
            unsafe { dealloc(self.ptr, layout) };
            self.ptr = core::ptr::null_mut();
        }
    }
}

/// Represents a single thread of execution in Emuru.
///
/// Stripped of all VFS bloat, this object exists purely to manage CPU time
/// and memory space isolation. Resource tracking (like memory regions or devices)
/// is handled by the overarching process slab, not the core task struct itself.
#[derive(Debug)]
pub struct Task {
    /// The saved register state of the task when preempted.
    pub context: CpuContext,
    /// The physical page-table root plus its x86_64 process-context identifier.
    pub page_table_root: u64,
    /// The base virtual address of the task's kernel stack.
    pub kernel_stack_top: u64,
    /// Process whose address space and capability table this thread executes.
    /// Kernel-only tasks deliberately leave this empty.
    pub process: Option<crate::objects::EmuruHandle>,
    /// Process-local thread identifier. Zero is reserved for kernel/test tasks.
    pub tid: u64,
    /// The current scheduling state of the task.
    pub state: TaskState,
    /// Priority level for the scheduler (0 = Highest, 255 = Lowest).
    pub priority: u8,
    pub scheduling_class: SchedulingClass,
    /// Original priority level to restore after priority inheritance boosts.
    pub original_priority: u8,
    /// CPU whose run queue currently owns this task. Kept stable across wakeups
    /// for cache locality; the load balancer may migrate it explicitly.
    pub assigned_cpu: u16,
    /// Authoritative CPU-owned remaining execution budget. `u64::MAX` denotes
    /// an unbudgeted task. Replenishment may publish from another CPU, so this
    /// state is atomic rather than protected by the lifecycle arena.
    sched_budget_remaining: AtomicU64,
    /// Distinguishes scheduler budget throttling from IPC/mutex blocking.
    budget_throttled: AtomicBool,
    /// Explicit membership bit; inferring membership from null intrusive links
    /// fails for a one-element queue and permits duplicate insertion.
    pub on_run_queue: bool,
    /// Aligned buffer for saving FPU and SSE state via fxsave/fxrstor
    pub fpu_state: FpuState,
    /// Marks whether the object is actively valid in the arena.
    active: bool,
    /// Optional bound scheduling context capability.
    pub sched_ctx: Option<crate::objects::EmuruHandle>,
    /// Intrusive links are independent for each queue family. Sharing one pair
    /// lets blocking a runnable task silently corrupt the scheduler run queue.
    pub run_prev: Option<crate::objects::EmuruHandle>,
    pub run_next: Option<crate::objects::EmuruHandle>,
    pub wait_prev: Option<crate::objects::EmuruHandle>,
    pub wait_next: Option<crate::objects::EmuruHandle>,
    owned_kernel_stack: Option<KernelStack>,
}

impl Task {
    /// Initializes a new bare-metal task object.
    ///
    /// Caller must allocate the kernel stack and page tables beforehand and
    /// pass the absolute hardware values.
    #[inline(always)]
    pub fn new(
        entry_rip: u64,
        user_rsp: u64,
        page_table_root: u64,
        kernel_stack_top: u64,
        priority: u8,
        is_user_mode: bool,
    ) -> Self {
        // x86_64 privilege rings (Ring 3 = User, Ring 0 = Kernel)
        let (cs, ss) = if is_user_mode {
            (
                crate::interrupts::gdt::USER_CODE_SELECTOR as u64,
                crate::interrupts::gdt::USER_DATA_SELECTOR as u64,
            )
        } else {
            (
                crate::interrupts::gdt::KERNEL_CODE_SELECTOR as u64,
                crate::interrupts::gdt::KERNEL_DATA_SELECTOR as u64,
            )
        };

        let context = CpuContext {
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
            rip: entry_rip,
            cs,
            rflags: 0x202, // Interrupts enabled (IF = 1), bit 1 always 1
            rsp: user_rsp,
            ss,
        };

        Self {
            context,
            page_table_root,
            kernel_stack_top,
            process: None,
            tid: 0,
            state: TaskState::Ready,
            priority,
            scheduling_class: SchedulingClass::RealTime,
            original_priority: priority,
            assigned_cpu: 0,
            sched_budget_remaining: AtomicU64::new(u64::MAX),
            budget_throttled: AtomicBool::new(false),
            on_run_queue: false,
            fpu_state: FpuState::new(),
            active: true,
            sched_ctx: None,
            run_prev: None,
            run_next: None,
            wait_prev: None,
            wait_next: None,
            owned_kernel_stack: None,
        }
    }

    pub fn make_best_effort(&mut self, priority: u8) {
        self.scheduling_class = SchedulingClass::BestEffort;
        self.priority = 128u8.saturating_add(priority.min(127));
        self.original_priority = self.priority;
    }

    pub fn make_real_time(&mut self, priority: u8) {
        self.scheduling_class = SchedulingClass::RealTime;
        self.priority = priority.min(127);
        self.original_priority = self.priority;
    }

    #[inline(always)]
    pub fn install_budget(&self, budget: u64) {
        self.sched_budget_remaining
            .store(budget, Ordering::Release);
    }

    #[inline(always)]
    pub fn budget_available(&self) -> bool {
        self.sched_ctx.is_none()
            || self.sched_budget_remaining.load(Ordering::Acquire) != 0
    }

    /// Saturating budget consumption by the CPU currently running this task.
    #[inline(always)]
    pub fn consume_budget(&self, elapsed: u64) -> u64 {
        let previous = self
            .sched_budget_remaining
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |remaining| {
                Some(remaining.saturating_sub(elapsed))
            })
            .unwrap_or_else(|remaining| remaining);
        previous.saturating_sub(elapsed)
    }

    #[inline(always)]
    pub fn mark_budget_throttled(&self) {
        self.budget_throttled.store(true, Ordering::Release);
    }

    #[inline(always)]
    pub fn take_budget_throttled(&self) -> bool {
        self.budget_throttled.swap(false, Ordering::AcqRel)
    }

    /// Binds a user thread to its process and installs a task-owned privileged
    /// transition stack. The caller must still enqueue the returned Task.
    pub fn bind_user_process(
        &mut self,
        process: crate::objects::EmuruHandle,
        tid: u64,
        kernel_stack_size: usize,
    ) -> Result<(), &'static str> {
        if !process.is_valid() || tid == 0 || self.context.cs & 3 != 3 {
            return Err("task: invalid user process binding");
        }
        let stack = KernelStack::new(kernel_stack_size)?;
        self.kernel_stack_top = stack.top();
        self.process = Some(process);
        self.tid = tid;
        self.owned_kernel_stack = Some(stack);
        Ok(())
    }

    /// Checks if the task is eligible to be dispatched to a CPU.
    #[inline(always)]
    pub const fn is_runnable(&self) -> bool {
        self.active && matches!(self.state, TaskState::Ready)
    }

    /// Transitions the task state safely.
    #[inline(always)]
    pub fn set_state(&mut self, new_state: TaskState) {
        if self.active {
            self.state = new_state;
        }
    }

    /// Prepares the task to be restored by the interrupt return sequence.
    /// Returns the pointer to the context that the assembly stub will pop from.
    #[inline(always)]
    pub fn context_ptr(&self) -> *const CpuContext {
        &self.context as *const _
    }

    /// Provides a mutable pointer to the context so the interrupt stub can save state.
    #[inline(always)]
    pub fn context_ptr_mut(&mut self) -> *mut CpuContext {
        &mut self.context as *mut _
    }
}

impl EmuruObject for Task {
    const TYPE_ID: u16 = TYPE_ID_TASK;

    /// Destroys the task, ensuring it can never be scheduled again.
    ///
    /// Note: Memory cleanup (freeing the page tables and kernel stack)
    /// is handled by the process manager observing this destruction,
    /// keeping the Task object's responsibilities perfectly separated.
    fn destroy(&mut self) {
        self.active = false;
        self.state = TaskState::Terminated;
        self.page_table_root = 0;
        self.kernel_stack_top = 0;
        self.process = None;
        self.tid = 0;
        self.run_prev = None;
        self.run_next = None;
        self.wait_prev = None;
        self.wait_next = None;
        self.sched_budget_remaining.store(0, Ordering::Release);
        self.budget_throttled.store(false, Ordering::Release);
        self.on_run_queue = false;
        self.owned_kernel_stack = None;

        // Zero out the CPU context to prevent credential/register leakage on free
        self.context = CpuContext::default();
    }
}

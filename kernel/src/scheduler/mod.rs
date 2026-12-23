// src/scheduler/mod.rs

pub mod ap_trampoline_bin;
pub mod async_task;
pub mod context;
pub mod executor;
pub mod mutex;
pub mod pcid;
pub mod percpu;
pub mod remote;
pub mod runqueue;
pub mod smp;
pub mod task_table;
pub mod waitqueue;

use crate::objects::{ChunkedObjectArena, CpuContext, EmuruHandle, Task, TaskState, TypedHandle};
use crate::scheduler::context::SchedContextObject;
use crate::sync::IrqSafeSpinlock;
use alloc::collections::BinaryHeap;
use core::cmp::Reverse;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use runqueue::RunQueue;

const INITIAL_TASK_CAPACITY: u32 = 4096;
const INITIAL_SCHED_CONTEXT_CAPACITY: u32 = 4096;

/// Global object arenas wrapped in IRQ-safe spinlocks to eliminate UB and static mut races.
pub static THREAD_SLAB: task_table::TaskArenaLock = task_table::TaskArenaLock::new();
pub static SCHEDCTX_SLAB: IrqSafeSpinlock<Option<ChunkedObjectArena<SchedContextObject>>> =
    IrqSafeSpinlock::new(None);
static REPLENISH_QUEUE: IrqSafeSpinlock<Option<BinaryHeap<Reverse<(u64, EmuruHandle)>>>> =
    IrqSafeSpinlock::new(None);
/// Each CPU owns its own run queue and therefore schedules without contending
/// on a machine-wide queue lock.
pub static RUN_QUEUES: [IrqSafeSpinlock<RunQueue>; percpu::MAX_CPUS] =
    [const { IrqSafeSpinlock::new(RunQueue::new()) }; percpu::MAX_CPUS];

#[inline]
pub fn run_queue_for_cpu(cpu_id: usize) -> &'static IrqSafeSpinlock<RunQueue> {
    &RUN_QUEUES[core::cmp::min(cpu_id, percpu::MAX_CPUS - 1)]
}

static XSTATE_MASK: AtomicU64 = AtomicU64::new(0);
static XSTATE_SIZE: AtomicUsize = AtomicUsize::new(512);
static PREEMPTION_ENABLED: AtomicBool = AtomicBool::new(false);
static ACTIVE_SCHED_CONTEXTS: AtomicUsize = AtomicUsize::new(0);

/// Calibrated cycles-per-microsecond for the current platform's TSC. Default
/// to 2000 (2 GHz) until calibrated at boot.
static CYCLES_PER_US: AtomicU64 = AtomicU64::new(2000);
pub fn set_preemption_enabled(enabled: bool) {
    PREEMPTION_ENABLED.store(enabled, Ordering::Release);
}

pub fn preemption_enabled() -> bool {
    PREEMPTION_ENABLED.load(Ordering::Acquire)
}

pub fn extended_state_layout() -> (usize, u64) {
    (
        XSTATE_SIZE.load(Ordering::Acquire),
        XSTATE_MASK.load(Ordering::Acquire),
    )
}

/// Returns calibrated cycles-per-microsecond for TSC timing.
#[inline]
pub fn cycles_per_us() -> u64 {
    CYCLES_PER_US.load(Ordering::Acquire)
}

/// Obtain TSC frequency from CPUID leaf 0x15 without delaying boot. Platforms
/// that do not enumerate the crystal clock retain the timer-based fallback.
unsafe fn calibrate_tsc() {
    use crate::scheduler::executor::read_tsc;
    let maximum_leaf = core::arch::x86_64::__cpuid(0).eax;
    if maximum_leaf >= 0x15 {
        let frequency = core::arch::x86_64::__cpuid_count(0x15, 0);
        if frequency.eax != 0 && frequency.ebx != 0 && frequency.ecx != 0 {
            let tsc_hz = (frequency.ecx as u128).saturating_mul(frequency.ebx as u128)
                / frequency.eax as u128;
            let cycles = (tsc_hz / 1_000_000) as u64;
            if (1..=20_000).contains(&cycles) {
                CYCLES_PER_US.store(cycles, Ordering::Release);
                crate::serial_log!("calibrated cycles_per_us = {} source=cpuid.15", cycles);
                return;
            }
        }
    }

    // PIT-referenced measurement taken while the LAPIC timer was calibrated.
    let pit = crate::interrupts::apic::PIT_TSC_PER_US.load(Ordering::Acquire);
    if (100..=20_000).contains(&pit) {
        CYCLES_PER_US.store(pit, Ordering::Release);
        crate::serial_log!("calibrated cycles_per_us = {} source=pit", pit);
        return;
    }
    // Compatibility path for older virtual CPUs and hardware without leaf
    // 0x15 crystal-frequency information.
    let start_ticks = crate::interrupts::get_system_ticks();
    let start_tsc = read_tsc();
    // Wait for 10 ticks (assumes tick is 1ms)
    let target = start_ticks.saturating_add(10);
    while crate::interrupts::get_system_ticks() < target {
        core::hint::spin_loop();
    }
    let end_tsc = read_tsc();
    let delta_tsc = end_tsc.saturating_sub(start_tsc);
    let delta_us = (target.saturating_sub(start_ticks)).saturating_mul(1000);
    if delta_us > 0 {
        let cps = delta_tsc / delta_us;
        if cps > 0 {
            CYCLES_PER_US.store(cps, Ordering::Release);
            crate::serial_log!("calibrated cycles_per_us = {} source=timer", cps);
        }
    }
}

/// The idle loop executed when no tasks are ready.
#[no_mangle]
pub unsafe extern "win64" fn idle_loop() -> ! {
    core::arch::asm!("sti");
    loop {
        core::arch::asm!("hlt", options(nomem, nostack, preserves_flags));
    }
}

/// Where a CPU goes when it has no runnable thread: the deferred-work loop
/// (surface and presentation workers), which halts when idle. Every CPU, not
/// just the APs at boot, must keep serving that work after it has run threads.
#[no_mangle]
pub unsafe extern "win64" fn idle_entry() -> ! {
    // Idle never keeps a departed process's page tables loaded: its parent
    // may free them as soon as it reaps the process.
    pcid::switch_to(pcid::kernel_root());
    executor::run_worker(percpu::cpu_id() as u8)
}

/// Configures control registers to enable SSE instructions and state saving (FXSAVE/FXRSTOR).
pub unsafe fn enable_sse() {
    let mut cr0: u64 = 0;
    let mut cr4: u64 = 0;
    core::arch::asm!("mov {}, cr0", out(reg) cr0, options(nomem, nostack, preserves_flags));
    cr0 &= !(1 << 2); // Clear EM (Emulation)
    cr0 |= 1 << 1; // Set MP (Monitor Coprocessor)
    core::arch::asm!("mov cr0, {}", in(reg) cr0, options(nostack, preserves_flags));

    core::arch::asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
    cr4 |= 1 << 9; // Set OSFXSR (FXSAVE/FXRSTOR support)
    cr4 |= 1 << 10; // Set OSXMMEXCPT (SIMD Exception support)
    let feature = core::arch::x86_64::__cpuid(1);
    let has_xsave = (feature.ecx & (1 << 26)) != 0;
    if has_xsave {
        cr4 |= 1 << 18; // OSXSAVE
    }
    core::arch::asm!("mov cr4, {}", in(reg) cr4, options(nostack, preserves_flags));

    if has_xsave {
        let supported = core::arch::x86_64::__cpuid_count(0x0d, 0);
        let supported_mask = ((supported.edx as u64) << 32) | supported.eax as u64;
        let mut enabled = supported_mask & 0b111; // x87, SSE, AVX
        if supported_mask & ((1 << 5) | (1 << 6) | (1 << 7)) == ((1 << 5) | (1 << 6) | (1 << 7)) {
            enabled |= (1 << 5) | (1 << 6) | (1 << 7); // AVX-512 state
        }
        if supported_mask & ((1 << 17) | (1 << 18)) == ((1 << 17) | (1 << 18)) {
            enabled |= (1 << 17) | (1 << 18); // AMX tile config/data
        }
        let low = enabled as u32;
        let high = (enabled >> 32) as u32;
        core::arch::asm!(
            "xsetbv",
            in("ecx") 0u32,
            in("eax") low,
            in("edx") high,
            options(nostack, preserves_flags)
        );
        let layout = core::arch::x86_64::__cpuid_count(0x0d, 0);
        XSTATE_SIZE.store((layout.ebx as usize).max(512), Ordering::Release);
        XSTATE_MASK.store(enabled, Ordering::Release);
    }

    // PCID is a per-logical-CPU CR4 feature, so both the BSP and every AP
    // enable it through this common early CPU initialization path.
    pcid::enable_local();
}

#[inline]
pub unsafe fn save_extended_state(state: &mut crate::objects::task::FpuState) {
    let mask = state.xsave_mask();
    if mask == 0 {
        core::arch::asm!("fxsave64 [{0}]", in(reg) state.as_mut_ptr(), options(nostack));
    } else {
        core::arch::asm!(
            "xsave64 [{ptr}]",
            ptr = in(reg) state.as_mut_ptr(),
            in("eax") mask as u32,
            in("edx") (mask >> 32) as u32,
            options(nostack)
        );
    }
}

#[inline]
pub unsafe fn restore_extended_state(state: &crate::objects::task::FpuState) {
    let mask = state.xsave_mask();
    if mask == 0 {
        core::arch::asm!("fxrstor64 [{0}]", in(reg) state.as_ptr(), options(nostack));
    } else {
        core::arch::asm!(
            "xrstor64 [{ptr}]",
            ptr = in(reg) state.as_ptr(),
            in("eax") mask as u32,
            in("edx") (mask >> 32) as u32,
            options(nostack)
        );
    }
}

/// Initializes the global scheduler and object slabs.
pub unsafe fn init() {
    // Enable SSE and FPU state saving
    enable_sse();
    crate::serial_log!(
        "scheduler: address-space switching mode={}",
        if pcid::enabled() { "PCID" } else { "legacy" }
    );

    // Start with useful headroom, then grow in non-moving chunks so saved task
    // context pointers remain valid while the kernel creates more objects.
    let task_cap = INITIAL_TASK_CAPACITY;
    {
        let mut tasks = THREAD_SLAB.lock();
        THREAD_SLAB.clear_registry();
        *tasks = Some(ChunkedObjectArena::new(task_cap));
    }

    let sched_ctx_cap = INITIAL_SCHED_CONTEXT_CAPACITY;
    *SCHEDCTX_SLAB.lock() = Some(ChunkedObjectArena::new(sched_ctx_cap));
    *REPLENISH_QUEUE.lock() = Some(BinaryHeap::with_capacity(sched_ctx_cap as usize));

    let cpuid = core::arch::x86_64::__cpuid(1);
    let logical_cpus = core::cmp::max(2, ((cpuid.ebx >> 16) & 0xff) as usize);
    executor::init(core::cmp::min(logical_cpus, percpu::MAX_CPUS));

    // Calibrate the TSC frequency against the system tick timer so that all
    // budget and quantum math uses a platform-correct cycles-per-microsecond
    // value instead of the previous hard-coded assumption.
    calibrate_tsc();

    // Register the bootstrap processor before any scheduler operation queries
    // the current CPU. APs register themselves during their startup path.
    let bsp_apic_id = ((cpuid.ebx >> 24) & 0xff) as u32;
    percpu::init_cpu(0, bsp_apic_id, None);
    pcid::register_current(0);
}

/// Discards scheduler-only harness objects before the production init graph is
/// launched. Address spaces and ProcessObjects are intentionally unaffected.
/// This is called with preemption disabled and no scheduled Task executing.
pub unsafe fn reset_task_runtime() {
    set_preemption_enabled(false);
    for cpu in 0..percpu::MAX_CPUS {
        *run_queue_for_cpu(cpu).lock() = RunQueue::new();
        percpu::set_current_task(cpu, None);
        crate::process::set_current(cpu, None);
    }
    {
        let mut tasks = THREAD_SLAB.lock();
        THREAD_SLAB.clear_registry();
        *tasks = Some(ChunkedObjectArena::new(INITIAL_TASK_CAPACITY));
    }
    *SCHEDCTX_SLAB.lock() = Some(ChunkedObjectArena::new(INITIAL_SCHED_CONTEXT_CAPACITY));
    ACTIVE_SCHED_CONTEXTS.store(0, Ordering::Release);
    remote::reset_all();
    *REPLENISH_QUEUE.lock() = Some(BinaryHeap::with_capacity(
        INITIAL_SCHED_CONTEXT_CAPACITY as usize,
    ));
}

/// Helper to allocate a Task from the global slab.
pub unsafe fn allocate_task(mut task: Task) -> Option<TypedHandle<Task>> {
    task.assigned_cpu = percpu::cpu_id() as u16;
    let mut thread_slab = THREAD_SLAB.lock();
    let slab = (*thread_slab).as_mut()?;
    let handle = slab.allocate(task)?;
    let pointer = slab.get_mut(handle)? as *mut Task;
    THREAD_SLAB.publish(handle.as_raw(), pointer);
    Some(handle)
}

#[cfg(feature = "boot-tests")]
pub unsafe fn task_registry_self_test() {
    let old = allocate_task(Task::new(1, 2, 0, 4, 1, false))
        .expect("task registry: initial allocation failed");
    {
        let tasks = THREAD_SLAB.hot();
        assert!(tasks.get(old.as_raw()).is_some());
    }
    {
        let mut tasks = THREAD_SLAB.lock();
        tasks
            .as_mut()
            .and_then(|arena| arena.get_mut(old))
            .expect("task registry: allocated task missing")
            .state = TaskState::Terminated;
    }
    reap_terminated_task(old.as_raw()).expect("task registry: initial reap failed");
    {
        let tasks = THREAD_SLAB.hot();
        assert!(tasks.get(old.as_raw()).is_none());
    }

    let replacement = allocate_task(Task::new(5, 6, 0, 8, 1, false))
        .expect("task registry: replacement allocation failed");
    assert_eq!(replacement.index(), old.index());
    assert_ne!(replacement.generation(), old.generation());
    {
        let tasks = THREAD_SLAB.hot();
        assert!(tasks.get(old.as_raw()).is_none());
        assert!(tasks.get(replacement.as_raw()).is_some());
    }
    {
        let mut tasks = THREAD_SLAB.lock();
        tasks
            .as_mut()
            .and_then(|arena| arena.get_mut(replacement))
            .expect("task registry: replacement task missing")
            .state = TaskState::Terminated;
    }
    reap_terminated_task(replacement.as_raw()).expect("task registry: replacement reap failed");
}

/// Helper to allocate a SchedContextObject from the global slab.
pub unsafe fn allocate_sched_context(
    sc: SchedContextObject,
) -> Option<TypedHandle<SchedContextObject>> {
    let mut schedctx_slab = SCHEDCTX_SLAB.lock();
    let slab = (*schedctx_slab).as_mut()?;
    let allocated = slab.allocate(sc);
    if allocated.is_some() {
        ACTIVE_SCHED_CONTEXTS.fetch_add(1, Ordering::AcqRel);
    }
    allocated
}

#[inline]
pub fn has_runnable_peer(cpu_id: usize) -> bool {
    !run_queue_for_cpu(cpu_id).lock().is_empty()
}

/// Enqueues a task handle into the scheduler runqueue.
pub unsafe fn enqueue(thread_h: EmuruHandle) {
    let target = THREAD_SLAB
        .lock()
        .as_ref()
        .and_then(|slab| slab.get(TypedHandle::from_raw_handle(thread_h)))
        .map_or_else(percpu::cpu_id, |task| task.assigned_cpu as usize);
    enqueue_on(target, thread_h);
}

/// A CPU with nothing to run and nothing on its way to it; `first` if it is one.
fn idle_cpu(first: usize) -> Option<usize> {
    (0..percpu::MAX_CPUS)
        .map(|offset| (first + offset) % percpu::MAX_CPUS)
        .find(|&cpu| {
            percpu::is_cpu_online(cpu)
                && percpu::current_task(cpu).is_none()
                && !remote::pending(cpu)
        })
}

/// Where a woken thread runs. Its last CPU, whose caches know it, unless that
/// one is occupied and another is idle: system calls run with interrupts
/// masked, so a control loop waiting behind a long one would miss its deadline
/// with the rest of the machine asleep. A thread woken by its own CPU stays:
/// the waker is usually about to block (a pipe, a wait), and if it is not,
/// `spread` moves one of them within a tick.
fn place(home: usize, thread_h: EmuruHandle) -> usize {
    let Some(source) = percpu::try_cpu_id() else {
        return home;
    };
    if source == home || percpu::current_task(home).is_none() {
        return home;
    }
    // In this order: see `set_departing`.
    if percpu::current_task(home) == Some(thread_h) || percpu::is_departing(thread_h) {
        return home;
    }
    if !THREAD_SLAB
        .hot()
        .get(thread_h)
        .is_some_and(|task| task.process.is_some())
    {
        return home;
    }
    idle_cpu(source).unwrap_or(home)
}

/// Starts a new user thread, on an idle CPU if there is one.
pub unsafe fn start_task(thread_h: EmuruHandle) {
    let here = percpu::cpu_id();
    if !preemption_enabled() {
        return enqueue(thread_h);
    }
    match idle_cpu((here + 1) % percpu::MAX_CPUS) {
        Some(cpu) if cpu != here && remote::push(cpu, thread_h) => {
            trigger_resched_ipi(percpu::get_apic_id(cpu) as u8);
        }
        _ => enqueue(thread_h),
    }
}

/// From the timer: hands one waiting user thread to an idle CPU.
pub unsafe fn spread(cpu_id: usize) {
    let Some(target) = idle_cpu((cpu_id + 1) % percpu::MAX_CPUS) else {
        return;
    };
    let moved = {
        let mut tasks = THREAD_SLAB.hot();
        let mut rq = run_queue_for_cpu(cpu_id).lock();
        let Some(prio) = rq.find_highest_priority() else {
            return;
        };
        let mut next = rq.queues[prio as usize].head;
        let mut found = None;
        while let Some(handle) = next {
            let Some(task) = tasks.get(handle) else { break };
            if task.process.is_some() && task.is_runnable() && !percpu::is_departing(handle) {
                found = Some(handle);
                break;
            }
            next = task.run_next;
        }
        if let Some(handle) = found {
            rq.dequeue(handle, &mut tasks);
        }
        found
    };
    if let Some(handle) = moved {
        if remote::push(target, handle) {
            trigger_resched_ipi(percpu::get_apic_id(target) as u8);
        } else {
            enqueue_on(cpu_id, handle);
        }
    }
}

pub fn task_cpu(thread_h: EmuruHandle) -> Option<usize> {
    THREAD_SLAB
        .lock()
        .as_ref()
        .and_then(|slab| slab.get(TypedHandle::from_raw_handle(thread_h)))
        .map(|task| task.assigned_cpu as usize)
}

pub unsafe fn wake_task(thread_h: EmuruHandle) {
    let cpu = task_cpu(thread_h).unwrap_or(0);
    crate::trace::record(crate::trace::Event::TaskWake, thread_h.as_u64());
    route_wakeup(cpu, thread_h);
}

/// Input wakeups have their own trace event so IRQ-to-task-wake latency remains
/// directly measurable while sharing the scheduler's cross-CPU routing path.
pub unsafe fn wake_input_task(thread_h: EmuruHandle) {
    let cpu = task_cpu(thread_h).unwrap_or(0);
    crate::trace::record(crate::trace::Event::InputTaskWake, thread_h.as_u64());
    route_wakeup(cpu, thread_h);
}

/// Routes a wakeup without allowing a remote producer to take the target CPU's
/// runqueue lock. Offline CPUs and bounded-mailbox overflow retain the existing
/// direct insertion path so a wakeup is never lost.
unsafe fn route_wakeup(cpu_id: usize, thread_h: EmuruHandle) {
    let target = place(core::cmp::min(cpu_id, percpu::MAX_CPUS - 1), thread_h);
    let source = percpu::try_cpu_id();
    let remote_target = source.is_some_and(|cpu| cpu != target) && percpu::is_cpu_online(target);

    if remote_target && remote::push(target, thread_h) {
        trigger_resched_ipi(percpu::get_apic_id(target) as u8);
        return;
    }

    enqueue_on(target, thread_h);
    // A local wake can occur while this CPU is executing its kernel idle loop
    // (keyboard IRQ is the common case). Merely inserting into the local run
    // queue leaves that loop to return to HLT without entering the scheduler.
    // Use the same reschedule doorbell for local and remote producers.
    if source.is_some() && percpu::is_cpu_online(target) {
        trigger_resched_ipi(percpu::get_apic_id(target) as u8);
    }
}

/// Enqueues on a specific CPU, preserving locality while permitting explicit
/// wakeup placement and future NUMA-aware load balancing.
pub unsafe fn enqueue_on(cpu_id: usize, thread_h: EmuruHandle) {
    let target_cpu = core::cmp::min(cpu_id, percpu::MAX_CPUS - 1);
    let mut thread_slab_guard = THREAD_SLAB.lock();
    if let Some(thread_slab) = (*thread_slab_guard).as_mut() {
        if let Some(task) = thread_slab.get_mut(TypedHandle::from_raw_handle(thread_h)) {
            task.assigned_cpu = target_cpu as u16;
        }
        let mut rq = run_queue_for_cpu(target_cpu).lock();
        rq.enqueue(thread_h, thread_slab);
    }
}
/// Dequeues a task handle from the scheduler runqueue.
pub unsafe fn dequeue(thread_h: EmuruHandle) {
    let mut thread_slab_guard = THREAD_SLAB.lock();

    let thread_slab = thread_slab_guard.as_mut().unwrap();
    let cpu_id = thread_slab
        .get(TypedHandle::from_raw_handle(thread_h))
        .map_or(0, |task| task.assigned_cpu as usize);
    let mut rq = run_queue_for_cpu(cpu_id).lock();

    rq.dequeue(thread_h, thread_slab);
}

/// Yield the current thread running on `cpu_id` to the end of its priority queue.
pub unsafe fn yield_now(cpu_id: usize) {
    if let Some(curr_h) = percpu::current_task(cpu_id) {
        let mut thread_slab = THREAD_SLAB.lock();
        if let Some(slab) = (*thread_slab).as_mut() {
            if let Some(task) = slab.get_mut(TypedHandle::from_raw_handle(curr_h)) {
                task.state = TaskState::Ready;
                task.assigned_cpu = cpu_id as u16;
                let mut rq = run_queue_for_cpu(cpu_id).lock();
                rq.enqueue(curr_h, slab);
            }
        }
    }
    schedule_internal(cpu_id);
}

/// Set priority of a thread/task.
pub unsafe fn set_priority(thread_h: EmuruHandle, new_prio: u8) -> Result<(), &'static str> {
    let mut thread_slab_guard = THREAD_SLAB.lock();
    let thread_slab = (*thread_slab_guard)
        .as_mut()
        .ok_or("THREAD_SLAB not initialized")?;

    let typed_h = TypedHandle::<Task>::from_raw_handle(thread_h);

    // 1. Extract old_prio and check in_runqueue in a limited scope
    let (old_prio, in_runqueue, class) = {
        let task = thread_slab
            .get_mut(typed_h)
            .ok_or("Invalid or stale thread handle")?;
        let op = task.priority;
        let class = task.scheduling_class;
        let normalized = match class {
            crate::objects::SchedulingClass::RealTime => new_prio.min(127),
            crate::objects::SchedulingClass::BestEffort => 128u8.saturating_add(new_prio.min(127)),
        };
        if op == normalized {
            return Ok(()); // Early return inside scope is fine if handled, but let's keep it clean
        }
        (op, task.on_run_queue, class)
    }; // <-- `task` borrow is dropped here!

    let new_prio = match class {
        crate::objects::SchedulingClass::RealTime => new_prio.min(127),
        crate::objects::SchedulingClass::BestEffort => 128u8.saturating_add(new_prio.min(127)),
    };

    if old_prio == new_prio {
        return Ok(());
    }

    let cpu_id = thread_slab
        .get(typed_h)
        .ok_or("Invalid or stale thread handle")?
        .assigned_cpu as usize;
    let mut rq = run_queue_for_cpu(cpu_id).lock();

    if in_runqueue {
        rq.dequeue(thread_h, thread_slab); // Safe now because `task` borrow is dead

        // Re-borrow task to update priority
        let task = thread_slab
            .get_mut(typed_h)
            .ok_or("Invalid or stale thread handle")?;
        task.priority = new_prio;

        rq.enqueue(thread_h, thread_slab); // Re-enqueue with new priority
    } else {
        let task = thread_slab
            .get_mut(typed_h)
            .ok_or("Invalid or stale thread handle")?;
        task.priority = new_prio;
    }

    Ok(())
}

/// Changes scheduler class without allowing a best-effort task to occupy the
/// real-time priority band. Requeueing is atomic with respect to selection.
pub unsafe fn set_scheduling_class(
    thread_h: EmuruHandle,
    class: crate::objects::SchedulingClass,
    class_priority: u8,
) -> Result<(), &'static str> {
    let mut guard = THREAD_SLAB.lock();
    let slab = guard.as_mut().ok_or("THREAD_SLAB not initialized")?;
    let typed = TypedHandle::<Task>::from_raw_handle(thread_h);
    let (cpu, queued) = slab
        .get(typed)
        .map(|task| (task.assigned_cpu as usize, task.on_run_queue))
        .ok_or("Invalid or stale thread handle")?;
    let mut rq = run_queue_for_cpu(cpu).lock();
    if queued {
        rq.dequeue(thread_h, slab);
    }
    let task = slab
        .get_mut(typed)
        .ok_or("Invalid or stale thread handle")?;
    match class {
        crate::objects::SchedulingClass::RealTime => task.make_real_time(class_priority),
        crate::objects::SchedulingClass::BestEffort => task.make_best_effort(class_priority),
    }
    if queued {
        rq.enqueue(thread_h, slab);
    }
    Ok(())
}
/// Bind a scheduling context (budget/period) to a thread/task.
pub unsafe fn bind_sched_ctx(thread_h: EmuruHandle, sc_h: EmuruHandle) -> Result<(), &'static str> {
    let mut thread_slab_guard = THREAD_SLAB.lock();
    let mut schedctx_slab_guard = SCHEDCTX_SLAB.lock();

    let thread_slab = (*thread_slab_guard)
        .as_mut()
        .ok_or("THREAD_SLAB not initialized")?;
    let schedctx_slab = (*schedctx_slab_guard)
        .as_mut()
        .ok_or("SCHEDCTX_SLAB not initialized")?;

    let task = thread_slab
        .get_mut(TypedHandle::from_raw_handle(thread_h))
        .ok_or("Invalid or stale thread handle")?;
    let sc = schedctx_slab
        .get_mut(TypedHandle::from_raw_handle(sc_h))
        .ok_or("Invalid or stale scheduling context handle")?;

    task.sched_ctx = Some(sc_h);
    task.install_budget(sc.budget);
    sc.owner = Some(thread_h);
    let now = crate::interrupts::get_system_ticks().saturating_mul(1000);
    sc.last_replenish = now;
    if let Some(queue) = REPLENISH_QUEUE.lock().as_mut() {
        queue.push(Reverse((now.saturating_add(sc.period), sc_h)));
    }
    Ok(())
}

/// Perform periodic budget enforcement and replenishment.
pub unsafe fn tick(cpu_id: usize, ticks_elapsed: u64) -> bool {
    if ACTIVE_SCHED_CONTEXTS.load(Ordering::Acquire) == 0 {
        if cpu_id == 0 && executor::has_tasks() {
            executor::replenish_async_tasks();
        }
        return false;
    }
    let dt = ticks_elapsed * 1000; // time delta in microseconds
    let mut must_reschedule = false;

    // Budget consumption is owned by the CPU running the task. It therefore
    // needs neither the lifecycle arena lock nor the scheduling-context arena.
    {
        let mut tasks = THREAD_SLAB.hot();
        if let Some(curr_h) = percpu::current_task(cpu_id) {
            if let Some(task) = tasks.get_mut(curr_h) {
                if task.sched_ctx.is_some() && task.consume_budget(dt) == 0 {
                    task.state = TaskState::Blocked;
                    task.mark_budget_throttled();
                    crate::trace::record(crate::trace::Event::DeadlineMiss, curr_h.as_u64());
                    must_reschedule = true;
                }
            }
        }
    }

    // One designated CPU services the deadline heap. It publishes the renewed
    // budget atomically and queues only tasks that were actually throttled. One
    // expiration is detached per critical section so mailbox overflow can use
    // the ordinary lifecycle-safe fallback without nesting scheduler guards.
    if cpu_id == 0 {
        let current_time = crate::interrupts::get_system_ticks() * 1000;
        loop {
            let wake = {
                let tasks = THREAD_SLAB.hot();
                let mut schedctx_guard = SCHEDCTX_SLAB.lock();
                let mut deadlines_guard = REPLENISH_QUEUE.lock();
                let Some(schedctx_slab) = schedctx_guard.as_mut() else {
                    return false;
                };
                let Some(deadlines) = deadlines_guard.as_mut() else {
                    return false;
                };
                let Some(Reverse((deadline, sc_h))) = deadlines.peek().copied() else {
                    break;
                };
                if deadline > current_time {
                    break;
                }
                deadlines.pop();

                let wake =
                    if let Some(sc) = schedctx_slab.get_mut(TypedHandle::from_raw_handle(sc_h)) {
                        sc.last_replenish = current_time;
                        deadlines.push(Reverse((current_time.saturating_add(sc.period), sc_h)));
                        sc.owner.and_then(|task_h| {
                            let task = tasks.get(task_h)?;
                            task.install_budget(sc.budget);
                            task.take_budget_throttled()
                                .then_some((task.assigned_cpu as usize, task_h))
                        })
                    } else {
                        None
                    };
                wake
            };

            if let Some((target, task_h)) = wake {
                crate::trace::record(crate::trace::Event::TaskWake, task_h.as_u64());
                if percpu::current_task(target) == Some(task_h)
                    && percpu::is_cpu_online(target)
                    && remote::push_current(target, task_h)
                {
                    if target != cpu_id {
                        trigger_resched_ipi(percpu::get_apic_id(target) as u8);
                    }
                } else {
                    route_wakeup(target, task_h);
                }
            }
        }
    }

    if cpu_id == 0 {
        executor::replenish_async_tasks();
    }
    must_reschedule
}

/// Main scheduling entry point for a CPU core.
pub unsafe fn schedule(cpu_id: usize) {
    schedule_internal(cpu_id);
}

pub fn current_task_is_process_thread(cpu_id: usize) -> bool {
    let Some(handle) = percpu::current_task(cpu_id) else {
        return false;
    };
    THREAD_SLAB
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(handle)))
        .is_some_and(|task| task.process.is_some())
}

/// Terminates the current scheduled thread and rewrites the active interrupt or
/// syscall context with the next runnable task. The exiting context is never
/// placed back on a run queue.
pub unsafe fn terminate_current_from_context(cpu_id: usize, ctx_ptr: *mut CpuContext) {
    if let Some(handle) = percpu::current_task(cpu_id) {
        let mut tasks = THREAD_SLAB.lock();
        if let Some(task) = tasks
            .as_mut()
            .and_then(|arena| arena.get_mut(TypedHandle::from_raw_handle(handle)))
        {
            task.state = TaskState::Terminated;
            task.on_run_queue = false;
            task.run_prev = None;
            task.run_next = None;
        }
    }
    reschedule_from_interrupt(cpu_id, ctx_ptr);
}

/// Saves the syscall return context and parks the current thread without
/// enqueueing it. A completing object later calls `wake_task_with_result`.
pub unsafe fn block_current_from_context(
    cpu_id: usize,
    ctx_ptr: *mut CpuContext,
) -> Result<(), &'static str> {
    block_if(cpu_id, ctx_ptr, |_| true)
}

/// Blocks unless the timed wait `token` has been woken already.
pub unsafe fn block_waiting_from_context(
    cpu_id: usize,
    ctx_ptr: *mut CpuContext,
    token: u64,
) -> Result<(), &'static str> {
    block_if(cpu_id, ctx_ptr, |task| {
        crate::sleep::still_waiting(task, token)
    })
}

unsafe fn block_if(
    cpu_id: usize,
    ctx_ptr: *mut CpuContext,
    waiting: impl FnOnce(EmuruHandle) -> bool,
) -> Result<(), &'static str> {
    let handle = percpu::current_task(cpu_id).ok_or("scheduler: no current task")?;
    {
        let mut tasks = THREAD_SLAB.lock();
        let task = tasks
            .as_mut()
            .and_then(|arena| arena.get_mut(TypedHandle::from_raw_handle(handle)))
            .ok_or("scheduler: current task disappeared")?;
        if !waiting(handle) {
            return Err("scheduler: already woken");
        }
        task.context = *ctx_ptr;
        task.state = TaskState::Blocked;
        task.on_run_queue = false;
        task.run_prev = None;
        task.run_next = None;
    }
    reschedule_from_interrupt(cpu_id, ctx_ptr);
    Ok(())
}

pub unsafe fn wake_task_with_result(task_handle: EmuruHandle, result: u64) {
    let target = {
        let mut tasks = THREAD_SLAB.lock();
        let Some(task) = tasks
            .as_mut()
            .and_then(|arena| arena.get_mut(TypedHandle::from_raw_handle(task_handle)))
        else {
            return;
        };
        if task.state != TaskState::Blocked {
            return;
        }
        task.context.rax = result;
        task.state = TaskState::Ready;
        task.assigned_cpu as usize
    };
    crate::trace::record(crate::trace::Event::TaskWake, task_handle.as_u64());
    route_wakeup(target, task_handle);
}

/// Reclaims a task only after its final interrupt/syscall return has selected a
/// different context. This drops its dedicated kernel stack and FPU image and
/// advances the task-handle generation.
pub unsafe fn reap_terminated_task(task_handle: EmuruHandle) -> Result<(), &'static str> {
    for cpu in 0..percpu::MAX_CPUS {
        if percpu::current_task(cpu) == Some(task_handle) {
            return Err("scheduler: cannot reap a current task");
        }
    }
    let mut tasks = THREAD_SLAB.lock();
    let arena = tasks.as_mut().ok_or("scheduler: task arena unavailable")?;
    let typed = TypedHandle::from_raw_handle(task_handle);
    let task = arena.get(typed).ok_or("scheduler: stale task")?;
    if task.state != TaskState::Terminated || task.on_run_queue {
        return Err("scheduler: task is not terminated");
    }
    THREAD_SLAB.unpublish(task_handle);
    arena.free(typed)
}

/// Internal schedule routine. Per-CPU run queues permit different CPUs to
/// select work concurrently; the task arena remains the lifecycle boundary.
unsafe fn schedule_internal(cpu_id: usize) {
    let idle_context = percpu::idle_context_ptr(cpu_id);
    let mut tasks = THREAD_SLAB.hot();

    let mut rq = run_queue_for_cpu(cpu_id).lock();
    let mut next_task_handle: Option<EmuruHandle> = None;

    if let Some(mut prio) = rq.find_highest_priority() {
        loop {
            let queue = &rq.queues[prio as usize];
            let mut curr = queue.head;
            while let Some(curr_h) = curr {
                if let Some(task) = tasks.get(curr_h) {
                    if task.is_runnable() {
                        if task.budget_available() {
                            next_task_handle = Some(curr_h);
                            break;
                        }
                    }
                }
                curr = tasks.get(curr_h).and_then(|task| task.run_next);
            }

            if next_task_handle.is_some() || prio == 255 {
                break;
            }
            prio += 1;

            let mut found_next_prio = false;
            for p in (prio as usize)..256 {
                let idx = p / 64;
                let bit = p % 64;
                if (rq.bitmap[idx] & (1 << bit)) != 0 {
                    prio = p as u8;
                    found_next_prio = true;
                    break;
                }
            }
            if !found_next_prio {
                break;
            }
        }
    }

    let old_handle = percpu::current_task(cpu_id);
    if next_task_handle == old_handle {
        return;
    }

    if let Some(new_h) = next_task_handle {
        crate::trace::record(crate::trace::Event::TaskSwitch, new_h.as_u64());
        rq.dequeue(new_h, &mut tasks);
        let (new_page_table_root, new_kernel_stack, new_process, new_ctx_ptr) = {
            let new_task = tasks.get_mut(new_h).unwrap();
            new_task.state = TaskState::Running;
            (
                new_task.page_table_root,
                new_task.kernel_stack_top,
                new_task.process,
                new_task.context_ptr(),
            )
        };
        percpu::set_current_task(cpu_id, Some(new_h));
        crate::process::set_current(cpu_id, new_process.map(TypedHandle::from_raw_handle));
        crate::interrupts::gdt::set_rsp0(cpu_id, new_kernel_stack);

        // Retain translations belonging to other, uniquely tagged processes.
        pcid::switch_to(new_page_table_root);

        // Switch hardware CPU contexts
        let old_ctx_ptr = if let Some(old_h) = old_handle {
            if let Some(old_task) = tasks.get_mut(old_h) {
                if old_task.state == TaskState::Running {
                    old_task.state = TaskState::Ready;
                }
                save_extended_state(&mut old_task.fpu_state);
                old_task.context_ptr_mut()
            } else {
                idle_context
            }
        } else {
            idle_context
        };

        // Explicitly drop guards before context switch
        drop(rq);
        drop(tasks);

        switch_context(old_ctx_ptr, new_ctx_ptr);

        // Restore FPU/SSE state after context switch resumption
        if let Some(curr_h) = percpu::current_task(cpu_id) {
            let tasks = THREAD_SLAB.hot();
            if let Some(curr_task) = tasks.get(curr_h) {
                restore_extended_state(&curr_task.fpu_state);
            }
        }
    } else {
        percpu::set_current_task(cpu_id, None);
        crate::process::set_current(cpu_id, None);
        crate::interrupts::gdt::set_rsp0(cpu_id, 0);
        let old_ctx_ptr = if let Some(old_h) = old_handle {
            if let Some(old_task) = tasks.get_mut(old_h) {
                if old_task.state == TaskState::Running {
                    old_task.state = TaskState::Ready;
                }
                save_extended_state(&mut old_task.fpu_state);
                old_task.context_ptr_mut()
            } else {
                idle_context
            }
        } else {
            idle_context
        };

        drop(rq);
        drop(tasks);

        let idle = percpu::idle_frame(cpu_id);
        switch_context(old_ctx_ptr, &idle);
    }
}

#[unsafe(naked)]
#[no_mangle]
pub unsafe extern "win64" fn switch_context(old_ctx: *mut CpuContext, new_ctx: *const CpuContext) {
    core::arch::naked_asm!(
        // Save old context
        "mov [rcx + 0], r15",
        "mov [rcx + 8], r14",
        "mov [rcx + 16], r13",
        "mov [rcx + 24], r12",
        "mov [rcx + 64], rbp",
        "mov [rcx + 104], rbx",
        "mov rax, rsp",
        "add rax, 8",           // exclude return address
        "mov [rcx + 152], rax", // rsp
        "mov rax, [rsp]",       // return address
        "mov [rcx + 128], rax", // rip
        "pushfq",
        "pop rax",
        "mov [rcx + 144], rax", // rflags
        // Restore the target with interrupts held off until the final transfer.
        // Enabling IF before changing RSP/RIP leaves an interruptible, mixed
        // old/new context and can corrupt either task under timer pressure.
        "cli",
        "mov rax, [rdx + 128]", // rip
        "mov r11, [rdx + 144]", // rflags
        "and r11, -513",        // restore flags with IF cleared
        "push r11",
        "popfq",
        "mov r15, [rdx + 0]",
        "mov r14, [rdx + 8]",
        "mov r13, [rdx + 16]",
        "mov r12, [rdx + 24]",
        "mov rbp, [rdx + 64]",
        "mov rbx, [rdx + 104]",
        "mov rsp, [rdx + 152]", // rsp
        "push rax",             // ret target on the new stack
        "test qword ptr [rdx + 144], 512",
        "jz 2f",
        // STI's interrupt shadow covers the immediately following RET, so an
        // IRQ observes either the old context or the fully installed target.
        "sti",
        "2:",
        "ret"
    );
}

/// Rust handler invoked by reschedule IPI handler (vector 0x80).
#[no_mangle]
pub unsafe extern "C" fn resched_handler_rust(ctx_ptr: *mut CpuContext) {
    let _interrupt_trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter,
        crate::trace::Event::InterruptExit,
        128,
    );
    percpu::note_kernel_entry();
    crate::interrupts::apic::lapic_eoi();
    reschedule_from_interrupt(percpu::cpu_id(), ctx_ptr);
}

/// The interrupted thread's XMM registers, kept by the entry stub directly
/// below the `CpuContext` it passes. By the time Rust reaches the scheduler
/// the live registers are already the kernel's.
#[repr(C, align(16))]
pub struct VectorFrame {
    xmm: [u8; 256],
    /// Nonzero when `xmm` holds a thread's registers for the stub to load.
    /// Zero on entry from a system call, which preserves none.
    live: u64,
}

impl VectorFrame {
    pub fn set_live(&mut self, xmm: [u8; 256]) {
        self.xmm = xmm;
        self.live = 1;
    }

    pub fn xmm(&self) -> &[u8; 256] {
        &self.xmm
    }
}

/// An entry frame as a stub lays it out, for callers that are not a stub.
#[repr(C, align(16))]
pub struct EntryFrame {
    pub vectors: VectorFrame,
    pub context: CpuContext,
}

impl EntryFrame {
    pub fn new(context: CpuContext) -> Self {
        Self {
            vectors: VectorFrame {
                xmm: [0; 256],
                live: 0,
            },
            context,
        }
    }

    /// Derived from the whole frame, so the scheduler may reach the registers.
    pub fn context_ptr(&mut self) -> *mut CpuContext {
        let base = self as *mut Self as *mut u8;
        unsafe { base.add(core::mem::offset_of!(EntryFrame, context)) as *mut CpuContext }
    }
}

const LEGACY_XMM: usize = 160;
const XSTATE_BV: usize = 512;
const XSTATE_SSE: u64 = 2;

unsafe fn vector_frame(ctx_ptr: *mut CpuContext) -> *mut VectorFrame {
    ((ctx_ptr as usize & !15) - core::mem::size_of::<VectorFrame>()) as *mut VectorFrame
}

/// Saves the outgoing thread's extended state, taking XMM from the entry frame.
unsafe fn save_from_frame(state: &mut crate::objects::task::FpuState, ctx_ptr: *mut CpuContext) {
    save_extended_state(state);
    let frame = vector_frame(ctx_ptr);
    let xmm = state.as_mut_ptr().add(LEGACY_XMM);
    if (*frame).live != 0 {
        core::ptr::copy_nonoverlapping((*frame).xmm.as_ptr(), xmm, 256);
    } else {
        core::ptr::write_bytes(xmm, 0, 256);
    }
    if state.xsave_mask() != 0 {
        *(state.as_mut_ptr().add(XSTATE_BV) as *mut u64) |= XSTATE_SSE;
    }
}

/// Loads the incoming thread's extended state, leaving XMM for the stub.
unsafe fn restore_to_frame(state: &crate::objects::task::FpuState, ctx_ptr: *mut CpuContext) {
    restore_extended_state(state);
    let frame = vector_frame(ctx_ptr);
    let present =
        state.xsave_mask() == 0 || *(state.as_ptr().add(XSTATE_BV) as *const u64) & XSTATE_SSE != 0;
    if present {
        core::ptr::copy_nonoverlapping(
            state.as_ptr().add(LEGACY_XMM),
            (*frame).xmm.as_mut_ptr(),
            256,
        );
    } else {
        (*frame).xmm = [0; 256];
    }
    (*frame).live = 1;
}

/// `ctx_ptr` must be the context of an entry stub (or an `EntryFrame`): the
/// vector registers are exchanged in the memory below it.
pub(crate) unsafe fn reschedule_from_interrupt(cpu_id: usize, ctx_ptr: *mut CpuContext) {
    let _switch_trace = crate::trace::PairGuard::new(
        crate::trace::Event::ContextSwitchBegin,
        crate::trace::Event::ContextSwitchEnd,
        cpu_id as u64,
    );
    // Task storage is non-moving. Dispatch enters a shared quiescence section
    // and resolves generation-checked stable pointers instead of serializing
    // every CPU on the lifecycle arena lock.
    let mut tasks = THREAD_SLAB.hot();
    let mut rq = run_queue_for_cpu(cpu_id).lock();

    // 1. Save state of currently preempted task
    let old_handle = percpu::current_task(cpu_id);
    let mut preempted = None;
    if let Some(old_h) = old_handle {
        // This CPU keeps executing on the outgoing thread's kernel stack (and,
        // until the switch below, its page tables) up to the final iretq.
        // Nobody may reap it, or run it elsewhere, until the next entry.
        percpu::set_departing(cpu_id, old_h);
        if let Some(old_task) = tasks.get_mut(old_h) {
            if old_task.state == TaskState::Running {
                old_task.state = TaskState::Ready;
                old_task.context = *ctx_ptr;
                save_from_frame(&mut old_task.fpu_state, ctx_ptr);
                preempted = Some(old_h);
            } else if old_task.state == TaskState::Blocked {
                // A blocking syscall has already linked this task into its
                // wait object. Preserve the syscall-return frame without
                // making the task runnable until that object signals it.
                old_task.context = *ctx_ptr;
                save_from_frame(&mut old_task.fpu_state, ctx_ptr);
            } else if old_task.state == TaskState::Ready {
                // Woken between blocking and here. `block_if` has saved the
                // frame and the waker has put the result in it.
                save_from_frame(&mut old_task.fpu_state, ctx_ptr);
            }
        }
    }

    // Drain after saving a blocking current task. A remote wake racing that
    // block can then make it Ready without suppressing its context save.
    remote::drain(cpu_id, |handle| {
        if let Some(task) = tasks.get_mut(handle) {
            task.assigned_cpu = cpu_id as u16;
        }
        rq.enqueue(handle, &mut tasks);
    });
    // Behind whatever just woke: a thread that slept for its deadline goes
    // before one that has been running.
    if let Some(old_h) = preempted {
        rq.enqueue(old_h, &mut tasks);
    }

    // 2. Select next ready task via O(1) Runqueue priority scan
    let mut next_task_handle: Option<EmuruHandle> = None;
    if let Some(mut prio) = rq.find_highest_priority() {
        loop {
            let queue = &rq.queues[prio as usize];
            let mut curr = queue.head;
            while let Some(curr_h) = curr {
                if let Some(task) = tasks.get(curr_h) {
                    if task.is_runnable() {
                        if task.budget_available() {
                            next_task_handle = Some(curr_h);
                            break;
                        }
                    }
                }
                curr = tasks.get(curr_h).and_then(|task| task.run_next);
            }
            if next_task_handle.is_some() || prio == 255 {
                break;
            }
            prio += 1;

            let mut found_next_prio = false;
            for p in (prio as usize)..256 {
                let idx = p / 64;
                let bit = p % 64;
                if (rq.bitmap[idx] & (1 << bit)) != 0 {
                    prio = p as u8;
                    found_next_prio = true;
                    break;
                }
            }
            if !found_next_prio {
                break;
            }
        }
    }

    if let Some(new_h) = next_task_handle {
        crate::trace::record(crate::trace::Event::TaskSwitch, new_h.as_u64());
        rq.dequeue(new_h, &mut tasks);
        if let Some(new_task) = tasks.get_mut(new_h) {
            new_task.state = TaskState::Running;
            percpu::set_current_task(cpu_id, Some(new_h));
            crate::process::set_current(cpu_id, new_task.process.map(TypedHandle::from_raw_handle));
            crate::interrupts::gdt::set_rsp0(cpu_id, new_task.kernel_stack_top);

            *ctx_ptr = new_task.context;
            restore_to_frame(&new_task.fpu_state, ctx_ptr);

            pcid::switch_to(new_task.page_table_root);
        }
    } else {
        percpu::set_current_task(cpu_id, None);
        crate::process::set_current(cpu_id, None);
        crate::interrupts::gdt::set_rsp0(cpu_id, 0);
        // `ctx_ptr` lives on the departing thread's kernel stack, which is
        // only guaranteed mapped under that thread's own tables: the final
        // iretq must still read it through them. `idle_entry` moves to the
        // kernel root once it runs on the (globally mapped) idle stack.
        *ctx_ptr = percpu::idle_frame(cpu_id);
    }
}

/// Sends a reschedule Inter-Processor Interrupt (IPI) to the target APIC ID.
pub unsafe fn trigger_resched_ipi(apic_id: u8) {
    let cpu = percpu::cpu_id();
    let local_apic_id = percpu::get_apic_id(cpu) as u8;
    if apic_id == local_apic_id {
        // Do not route a self-reschedule through ICR_HIGH plus a physical
        // destination. Some QEMU/UTM xAPIC combinations leave delivery status
        // asserted during that handoff. Destination shorthand is the hardware
        // self-IPI path and cannot target the wrong logical processor.
        let _ = crate::interrupts::apic::send_self_ipi(128);
    } else {
        let _ = crate::interrupts::apic::send_fixed_ipi(apic_id, 128);
    }
}

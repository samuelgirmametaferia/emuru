// src/scheduler/executor.rs

use crate::scheduler::async_task::{AsyncTask, AsyncTaskState};
use crate::scheduler::mutex::Mutex;
use alloc::boxed::Box;
use alloc::sync::Arc;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering as AtomicOrdering};
use core::task::Waker;

static WORKER_QUEUES_PTR: AtomicPtr<Vec<WorkerQueue>> = AtomicPtr::new(core::ptr::null_mut());
static ASYNC_TASKS: AtomicU64 = AtomicU64::new(0);

/// CPU-local queue for asynchronous tasks.
pub struct WorkerQueue {
    /// List of tasks currently assigned to this CPU core.
    pub tasks: Mutex<Vec<Arc<AsyncTask>>>,
    /// Global virtual time (vtime) of this CPU core in TSC cycles, updated by EEVDF math.
    pub vtime: AtomicU64,
}

/// Reads the x86_64 Time Stamp Counter (TSC) for high-resolution cycle timing.
#[inline(always)]
pub fn read_tsc() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        core::arch::asm!(
            "rdtsc",
            out("eax") low,
            out("edx") high,
            options(nomem, nostack, preserves_flags)
        );
    }
    ((high as u64) << 32) | (low as u64)
}

/// Initializes the multithreaded async executor safely.
pub unsafe fn init(num_cpus: usize) {
    let mut queues = Vec::with_capacity(num_cpus);
    for _ in 0..num_cpus {
        queues.push(WorkerQueue {
            tasks: Mutex::new(Vec::new()),
            vtime: AtomicU64::new(0),
        });
    }
    let boxed = Box::new(queues);
    WORKER_QUEUES_PTR.store(Box::into_raw(boxed), AtomicOrdering::Release);
    ASYNC_TASKS.store(0, AtomicOrdering::Release);
}

#[inline]
pub fn has_tasks() -> bool {
    ASYNC_TASKS.load(AtomicOrdering::Acquire) != 0
}

/// Safely retrieves a reference to the global worker queues.
#[inline(always)]
pub fn get_worker_queues() -> Option<&'static Vec<WorkerQueue>> {
    let ptr = WORKER_QUEUES_PTR.load(AtomicOrdering::Acquire);
    if ptr.is_null() {
        None
    } else {
        unsafe { Some(&*ptr) }
    }
}

/// Helper to enqueue a task to a specific CPU core's queue.
pub unsafe fn enqueue_task_to_cpu(cpu: usize, task: Arc<AsyncTask>) {
    if let Some(queues) = get_worker_queues() {
        if let Some(queue) = queues.get(cpu) {
            let mut tasks = queue.tasks.lock();
            tasks.push(task);
            ASYNC_TASKS.fetch_add(1, AtomicOrdering::AcqRel);
            drop(tasks);
            if cpu != crate::scheduler::percpu::cpu_id()
                && crate::scheduler::percpu::is_cpu_online(cpu)
            {
                crate::interrupts::apic::send_fixed_ipi(
                    crate::scheduler::percpu::get_apic_id(cpu) as u8,
                    129,
                );
            }
        }
    }
}

/// Steals a ready task from another CPU queue using a non-blocking `try_lock` search to avoid contention.
pub unsafe fn try_steal_task(cpu: usize) -> Option<Arc<AsyncTask>> {
    let queues = get_worker_queues()?;
    let num_cpus = queues.len();

    // Iterate through other CPU queues to find a task to steal
    for offset in 1..num_cpus {
        let other_cpu = (cpu + offset) % num_cpus;
        let other_queue = &queues[other_cpu];

        if let Some(mut other_tasks) = other_queue.tasks.try_lock() {
            // Keep at least one task to maintain core locality
            if other_tasks.len() > 1 {
                for idx in 0..other_tasks.len() {
                    let task = &other_tasks[idx];
                    if task.state.load(AtomicOrdering::Relaxed) == AsyncTaskState::Ready as u8 {
                        let stolen = other_tasks.swap_remove(idx);
                        stolen.last_cpu.store(cpu as u8, AtomicOrdering::Relaxed);
                        return Some(stolen);
                    }
                }
            }
        }
    }
    None
}

/// Selects the next eligible task using EEVDF (Earliest Eligible Virtual Deadline First) math.
pub unsafe fn select_next_task(cpu: usize) -> Option<Arc<AsyncTask>> {
    let queues = get_worker_queues()?;
    let queue = queues.get(cpu)?;

    let current_vtime = queue.vtime.load(AtomicOrdering::Relaxed);
    let mut tasks = queue.tasks.lock();
    if tasks.is_empty() {
        return None;
    }

    // Scan snapshot for EEVDF scheduling choice
    let mut best_idx: Option<usize> = None;
    let mut best_deadline = u64::MAX;

    for (idx, task) in tasks.iter().enumerate() {
        let state = task.state.load(AtomicOrdering::Relaxed);
        if state == AsyncTaskState::Ready as u8 {
            let remaining = task.remaining_cycles.load(AtomicOrdering::Acquire);

            if remaining > 0 {
                // EEVDF Math eligibility constraint: vruntime <= virtual system time
                let vruntime = task.vruntime.load(AtomicOrdering::Acquire);
                if vruntime <= current_vtime {
                    let vdeadline = task.virtual_deadline.load(AtomicOrdering::Acquire);
                    if vdeadline < best_deadline {
                        best_deadline = vdeadline;
                        best_idx = Some(idx);
                    }
                }
            }
        }
    }

    // Fallback: If no task is strictly eligible under vtime constraints,
    // grab any ready task with remaining budget to prevent core starvation.
    if best_idx.is_none() {
        for (idx, task) in tasks.iter().enumerate() {
            let state = task.state.load(AtomicOrdering::Relaxed);
            if state == AsyncTaskState::Ready as u8 {
                if task.remaining_cycles.load(AtomicOrdering::Acquire) > 0 {
                    best_idx = Some(idx);
                    break;
                }
            }
        }
    }

    best_idx.map(|idx| tasks.swap_remove(idx))
}

/// Runs the execution loop for a CPU core.
pub unsafe fn run_worker(cpu_id: u8) -> ! {
    loop {
        // Deferred kernel work is the scheduler's idle/best-effort class. A
        // reschedule IPI can replace this interrupt frame with any runnable
        // real-time or userspace Task, so GPU/display work never competes via
        // an independent production scheduling policy.
        if crate::gpu::run_surface_worker_once(cpu_id as usize) {
            continue;
        }
        if crate::display::run_present_worker_once(cpu_id as usize) {
            continue;
        }
        // Interrupts stay off meanwhile: a reschedule abandons this frame,
        // and with it any lock it held.
        core::arch::asm!("cli", options(nomem, nostack));
        crate::net::on_idle();
        core::arch::asm!("sti", options(nomem, nostack));
        if crate::serial::drain(64) {
            continue;
        }
        // Close enqueue-versus-HLT for the two bounded deferred sources. Task
        // dispatch uses vector 128 and therefore wakes/replaces this frame.
        core::arch::asm!("cli", options(nomem, nostack));
        if crate::gpu::surface_work_pending(cpu_id as usize)
            || crate::display::presentation_work_pending(cpu_id as usize)
        {
            core::arch::asm!("sti", options(nomem, nostack));
            continue;
        }
        core::arch::asm!("sti", "hlt", options(nomem, nostack));
    }
}

/// Executes a single async task, polling its future and updating EEVDF parameters.
pub unsafe fn execute_task(cpu_id: u8, task: Arc<AsyncTask>) {
    task.state
        .store(AsyncTaskState::Running as u8, AtomicOrdering::SeqCst);
    task.last_cpu.store(cpu_id, AtomicOrdering::Relaxed);

    // Create the waker context
    let waker = Waker::from(task.clone());
    let mut cx = core::task::Context::from_waker(&waker);

    // High-resolution start timing using TSC
    let start_tsc = read_tsc();

    let poll_result = {
        let mut future = task.future.lock();
        future.as_mut().poll(&mut cx)
    };

    // End timing
    let end_tsc = read_tsc();
    let elapsed = end_tsc.saturating_sub(start_tsc);

    let weight = (task.weight as u64).max(1);

    // Scope task updates so individual locks drop before locking queue.tasks to prevent deadlocks
    let remaining = {
        // Update accounting atomically to avoid per-task lock
        let vruntime_delta = (elapsed * 1024) / weight;
        // fetch_add returns previous value
        let prev_vr = task
            .vruntime
            .fetch_add(vruntime_delta, AtomicOrdering::SeqCst);
        let new_vr = prev_vr.saturating_add(vruntime_delta);

        let cycles_per_us = crate::scheduler::cycles_per_us();
        let quantum_cycles = 5000 * cycles_per_us; // 5ms in TSC cycles (calibrated)
        let deadline_delta = (quantum_cycles * 1024) / weight;
        let new_deadline = new_vr.saturating_add(deadline_delta);
        task.virtual_deadline
            .store(new_deadline, AtomicOrdering::SeqCst);

        // Decrement remaining budget with CAS loop to saturate at 0
        let mut prev_rem = task.remaining_cycles.load(AtomicOrdering::SeqCst);
        let remaining = loop {
            let new_rem = if prev_rem > elapsed {
                prev_rem - elapsed
            } else {
                0
            };
            match task.remaining_cycles.compare_exchange(
                prev_rem,
                new_rem,
                AtomicOrdering::SeqCst,
                AtomicOrdering::SeqCst,
            ) {
                Ok(_) => break new_rem,
                Err(next_prev) => prev_rem = next_prev,
            }
        };
        remaining
    };

    // Update the CPU's global virtual time (vtime) and re-enqueue task if needed
    if let Some(queues) = get_worker_queues() {
        if let Some(queue) = queues.get(cpu_id as usize) {
            let mut tasks = queue.tasks.lock();

            // Calculate active weights on this queue
            let mut total_weight = weight;
            for t in tasks.iter() {
                if t.state.load(AtomicOrdering::Relaxed) == AsyncTaskState::Ready as u8 {
                    total_weight += (t.weight as u64).max(1);
                }
            }

            // Clamp total_weight to at least 1 to prevent #DE Divide Error exception
            let total_weight = total_weight.max(1);

            // vtime += (elapsed * 1024) / total_weight
            let vtime_delta = (elapsed * 1024) / total_weight;
            let old_vtime = queue.vtime.load(AtomicOrdering::Relaxed);
            queue.vtime.store(
                old_vtime.saturating_add(vtime_delta),
                AtomicOrdering::Relaxed,
            );

            // Handle poll response
            match poll_result {
                core::task::Poll::Ready(()) => {
                    task.state
                        .store(AsyncTaskState::Finished as u8, AtomicOrdering::SeqCst);
                    ASYNC_TASKS.fetch_sub(1, AtomicOrdering::AcqRel);
                }
                core::task::Poll::Pending => {
                    if remaining == 0 {
                        // A wake racing with an exhausted poll is represented
                        // by this queue residence. Replenishment makes it Ready
                        // and explicitly kicks its CPU, so the notification
                        // cannot be stranded behind HLT.
                        task.state
                            .store(AsyncTaskState::Blocked as u8, AtomicOrdering::SeqCst);
                        // Keep one queue residence so periodic replenishment can
                        // find the throttled task without a second registry.
                        tasks.push(task.clone());
                    } else {
                        // A wake racing with poll changes Running to Ready. The
                        // task is still inserted exactly once in either state.
                        let _ = task.state.compare_exchange(
                            AsyncTaskState::Running as u8,
                            AsyncTaskState::Pending as u8,
                            AtomicOrdering::SeqCst,
                            AtomicOrdering::SeqCst,
                        );
                        tasks.push(task.clone());
                    }
                }
            }
        }
    }
}

/// Periodically replenishes budgets for all async tasks whose period has elapsed.
pub unsafe fn replenish_async_tasks() {
    if !has_tasks() {
        return;
    }
    let queues = match get_worker_queues() {
        Some(q) => q,
        None => return,
    };

    let current_time = crate::interrupts::get_system_ticks() * 1000;

    for queue in queues.iter() {
        let tasks = queue.tasks.lock();
        for task in tasks.iter() {
            let state = task.state.load(AtomicOrdering::Relaxed);

            let last = task.last_replenish.load(AtomicOrdering::Acquire);
            if current_time >= last.saturating_add(task.period) {
                task.last_replenish
                    .store(current_time, AtomicOrdering::SeqCst);
                let previous_remaining = task.remaining_cycles.swap(
                    task.budget * crate::scheduler::cycles_per_us(),
                    AtomicOrdering::SeqCst,
                );

                // Wake up throttled tasks
                if state == AsyncTaskState::Blocked as u8 {
                    task.state
                        .store(AsyncTaskState::Ready as u8, AtomicOrdering::SeqCst);
                }
                // A wake can race with the accounting tail and leave a Ready
                // task resident with zero budget. Replenishing it changes
                // eligibility just as surely as Blocked -> Ready, so kick the
                // owner in either case.
                if previous_remaining == 0
                    && (state == AsyncTaskState::Blocked as u8
                        || state == AsyncTaskState::Ready as u8)
                {
                    let cpu = task.last_cpu.load(AtomicOrdering::Relaxed) as usize;
                    if cpu != crate::scheduler::percpu::cpu_id()
                        && crate::scheduler::percpu::is_cpu_online(cpu)
                    {
                        crate::interrupts::apic::send_fixed_ipi(
                            crate::scheduler::percpu::get_apic_id(cpu) as u8,
                            129,
                        );
                    }
                }
            }
        }
    }
}

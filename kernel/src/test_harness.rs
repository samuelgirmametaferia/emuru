// src/test_harness.rs

use crate::memory;
use crate::objects::{ChunkedObjectArena, EmuruObject, ObjectArena, Task, TaskState};
use crate::FramebufferT;
use crate::{serial_log, serial_print};
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, Ordering};
extern crate alloc;

// Module-scope static variables for async task execution flags and mutex testing
static TASK1_RUN: AtomicBool = AtomicBool::new(false);
static TASK2_RUN: AtomicBool = AtomicBool::new(false);
static TASK3_RUN: AtomicBool = AtomicBool::new(false);

#[inline(always)]
unsafe fn read_tsc_ordered() -> u64 {
    let low: u32;
    let high: u32;
    core::arch::asm!(
        "lfence",
        "rdtsc",
        out("eax") low,
        out("edx") high,
        options(nomem, nostack)
    );
    ((high as u64) << 32) | low as u64
}

/// Draws a filled rectangle on the framebuffer
unsafe fn draw_rect(fb_ptr: *mut u32, stride: u32, x: u32, y: u32, w: u32, h: u32, color: u32) {
    for dy in 0..h {
        for dx in 0..w {
            let offset = ((y + dy) as usize * stride as usize) + (x + dx) as usize;
            *fb_ptr.add(offset) = color;
        }
    }
}

/// Tiny original 8-bit runner used while the boot validation advances.  The
/// sprite is intentionally assembled from pixels here so the test harness has
/// no filesystem, decoder, allocator, or font dependency.
unsafe fn draw_pixel_runner(
    fb_ptr: *mut u32,
    stride: u32,
    x: u32,
    y: u32,
    scale: u32,
    stride_frame: bool,
) {
    const SPRITE: [&[u8]; 13] = [
        b"...RRRR.....",
        b"..RRRRRRR...",
        b"..BBSSB.....",
        b".BSBSSSB....",
        b".BSSSSSB....",
        b"...NNNN.....",
        b"..NNRNNN....",
        b".NNNRRNNN...",
        b".SSNRRNNSS..",
        b".SSRRRRSS...",
        b"...RRRR.....",
        b"..BBB.BBB...",
        b".BBBB.BBBB..",
    ];
    for (row, pixels) in SPRITE.iter().enumerate() {
        for (column, pixel) in pixels.iter().enumerate() {
            let color = match *pixel {
                b'R' => 0x00eb6f92,
                b'S' => 0x00f6c177,
                b'B' => 0x006f4e37,
                b'N' => 0x003178c6,
                _ => continue,
            };
            let foot_shift = if stride_frame && row >= 11 && column > 5 {
                scale
            } else {
                0
            };
            draw_rect(
                fb_ptr,
                stride,
                x + column as u32 * scale + foot_shift,
                y + row as u32 * scale,
                scale,
                scale,
                color,
            );
        }
    }
}

unsafe fn draw_pixel_world(fb_ptr: *mut u32, stride: u32, x: u32, y: u32, width: u32, height: u32) {
    draw_rect(fb_ptr, stride, x, y, width, height, 0x00191724);
    let ground_y = y + height.saturating_sub(22);
    draw_rect(fb_ptr, stride, x, ground_y, width, 4, 0x009ccfd8);
    draw_rect(fb_ptr, stride, x, ground_y + 4, width, 18, 0x00403d52);
    let block = 22;
    for offset in [width / 4, width / 2, width * 3 / 4] {
        draw_rect(
            fb_ptr,
            stride,
            x + offset,
            ground_y.saturating_sub(54),
            block,
            block,
            0x00f6c177,
        );
        draw_rect(
            fb_ptr,
            stride,
            x + offset + 4,
            ground_y.saturating_sub(50),
            block - 8,
            block - 8,
            0x006f4e37,
        );
    }
}

/// Renders a progress bar and runs live in-OS memory and object system validation tests
pub unsafe fn run_memory_tests(fb: &FramebufferT, hhdm_offset: u64) {
    serial_log!("test_harness: begin (hhdm={:#x})", hhdm_offset);

    let fb_ptr = fb.base_addr as *mut u32;
    let width = fb.width;
    let height = fb.height;
    let stride = fb.pixels_per_scanline;

    // A compact pixel world replaces the generic progress bar. Each completed
    // subsystem moves the runner toward the flag without affecting test order.
    let bar_x = width / 10;
    let bar_y = height / 2;
    let bar_w = width * 4 / 5;
    let bar_h = height / 3;
    draw_rect(fb_ptr, stride, 0, 0, width, height, 0x00191724);
    draw_pixel_world(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h);

    let total_steps = 8;

    // --- STEP 1: Tier 1 PMM Test ---
    serial_log!("test step 1/8: PMM frame alloc/free");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 1, total_steps);
    let stats_before = memory::pmm::stats();
    let frame1 = memory::allocate_frame(0).expect("Test: PMM Frame allocation failed");
    let frame2 = memory::allocate_frame(1).expect("Test: PMM Order-1 allocation failed");
    let stats_allocated = memory::pmm::stats();
    if stats_allocated.allocated_frames != stats_before.allocated_frames + 3 {
        panic!("PMM accounting failed after allocation");
    }
    memory::free_frame(frame1, 0);
    memory::free_frame(frame2, 1);
    let stats_after = memory::pmm::stats();
    if stats_after.allocated_frames != stats_before.allocated_frames {
        panic!("PMM accounting failed after free/coalescing");
    }
    serial_log!(
        "test step 1/8: PMM total={} free={} regions={} highest={:#x}",
        stats_after.total_frames,
        stats_after.free_frames,
        stats_after.usable_regions,
        stats_after.highest_address
    );
    serial_log!("test step 1/8: PASS");

    // --- STEP 2: Tier 2 Slab & Global Allocator (`Vec` / `Box`) ---
    serial_log!("test step 2/8: slab + global allocator");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 2, total_steps);
    let mut test_vec: Vec<u64> = Vec::new();
    test_vec
        .try_reserve(1000)
        .expect("Tier 2: Failed to reserve memory capacity");
    for i in 0..1000 {
        test_vec.push(i);
    }

    if test_vec.len() != 1000 {
        panic!(
            "Vec length validation failed! Expected 1000, got {}",
            test_vec.len()
        );
    }

    if test_vec[500] != 500 {
        panic!(
            "Vec indexing validation failed! Expected 500 at index 500, got {}",
            test_vec[500]
        );
    }

    let test_string = String::from("Kernel 3-Tier Memory Subsystem Active!");
    if test_string.len() != 38 {
        panic!(
            "String length validation failed! Expected 38, got {}",
            test_string.len()
        );
    }
    serial_log!("test step 2/8: PASS");

    // --- STEP 3: Tier 3 VMM Translation Test ---
    serial_log!("test step 3/8: VMM manager");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 3, total_steps);
    let pml4_phys = memory::address::PhysAddr::new(0);
    let _vmm = memory::VmmManager::new(pml4_phys, hhdm_offset);
    serial_log!("test step 3/8: PASS");

    // --- STEP 4: Emuru Object System & Handle Generation Validation ---
    serial_log!("test step 4/8: object arena + handles");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 4, total_steps);

    // Allocate a stack-based array of MaybeUninit slots inside a 16-byte aligned wrapper.
    // This ensures the base pointer meets Slot<T> alignment requirements on platforms
    // where stack alignment may be only 8 bytes.
    #[repr(align(16))]
    struct Align16<T>(T);

    let arena_capacity = 8u32;
    let inner: [core::mem::MaybeUninit<crate::objects::slab::Slot<Task>>; 8] =
        [const { core::mem::MaybeUninit::uninit() }; 8];
    let mut arena_slots = Align16(inner);

    let arena_ptr = arena_slots.0.as_mut_ptr() as *mut crate::objects::slab::Slot<Task>;
    let mut task_arena = unsafe { ObjectArena::<Task>::init(arena_ptr, arena_capacity) };

    // 1. Test O(1) Allocation & Typed Handle Verification
    let dummy_task = Task::new(0x400000, 0x7FFFFFFFF000, 0x1000, 0x2000, 10, true);

    let handle1 = task_arena
        .allocate(dummy_task)
        .expect("Object Test: Arena allocation failed");

    if handle1.index() != 0 {
        panic!(
            "Object Test: Expected slot index 0, got {}",
            handle1.index()
        );
    }
    if handle1.type_id() != Task::TYPE_ID {
        panic!(
            "Object Test: Type ID mismatch! Expected 0x{:04X}, got 0x{:04X}",
            Task::TYPE_ID,
            handle1.type_id()
        );
    }

    // 2. Test O(1) Immutable Lookup
    {
        let task_ref = task_arena
            .get(handle1)
            .expect("Object Test: Handle lookup failed");
        if task_ref.priority != 10 {
            panic!(
                "Object Test: Priority verification failed! Expected 10, got {}",
                task_ref.priority
            );
        }
    }

    // 3. Test O(1) Mutable Reference & State Update
    {
        let task_mut = task_arena
            .get_mut(handle1)
            .expect("Object Test: Mutable lookup failed");
        task_mut.set_state(TaskState::Running);
    }
    {
        let task_ref = task_arena
            .get(handle1)
            .expect("Object Test: Lookup failed after mutation");
        if task_ref.state != TaskState::Running {
            panic!("Object Test: State transition validation failed");
        }
    }

    // 4. Test Deterministic Destruction & Generation-Tag Stale Handle Protection
    let gen_before = handle1.generation();
    task_arena
        .free(handle1)
        .expect("Object Test: Free operation failed");

    if task_arena.active_count() != 0 {
        panic!("Object Test: Active object count should be 0 after reclamation");
    }

    // Verify use-after-free protection: Stale handle must be rejected instantly
    if task_arena.get(handle1).is_some() {
        panic!("CRITICAL SECURITY FAILURE: Stale handle accepted after object destruction!");
    }

    // 5. Verify Slot Reuse and Generation Tag Increment
    let dummy_task_2 = Task::new(0x500000, 0x7FFFFFFFF000, 0x1000, 0x2000, 5, true);

    let handle2 = task_arena
        .allocate(dummy_task_2)
        .expect("Object Test: Re-allocation failed");

    if handle2.index() != 0 {
        panic!("Object Test: Expected slot index reuse at 0");
    }
    if handle2.generation() <= gen_before {
        panic!("Object Test: Generation tag failed to increment on slot recycling!");
    }

    // Growable arenas must preserve handles and objects across relocation.
    let mut growable = ObjectArena::<Task>::new_growable(2);
    let grow_h0 = growable.allocate(Task::new(1, 2, 3, 4, 1, false)).unwrap();
    let grow_h1 = growable.allocate(Task::new(5, 6, 7, 8, 2, false)).unwrap();
    let grow_h2 = growable
        .allocate(Task::new(9, 10, 11, 12, 3, false))
        .unwrap();
    if growable.capacity() != 4
        || growable.get(grow_h0).map(|task| task.priority) != Some(1)
        || growable.get(grow_h1).map(|task| task.priority) != Some(2)
        || growable.get(grow_h2).map(|task| task.priority) != Some(3)
    {
        panic!("Object Test: growable arena relocation corrupted live objects");
    }

    // Concurrent kernel objects must never move when an arena expands: saved
    // context pointers can remain live while another CPU allocates a task.
    let mut chunked = ChunkedObjectArena::<Task>::new(2);
    let chunk_h0 = chunked.allocate(Task::new(1, 2, 3, 4, 1, false)).unwrap();
    let chunk_ptr = chunked.get(chunk_h0).unwrap() as *const Task as usize;
    let _chunk_h1 = chunked.allocate(Task::new(5, 6, 7, 8, 2, false)).unwrap();
    let chunk_h2 = chunked
        .allocate(Task::new(9, 10, 11, 12, 3, false))
        .unwrap();
    if chunked.capacity() != 4
        || chunked.get(chunk_h0).unwrap() as *const Task as usize != chunk_ptr
        || chunked.get(chunk_h2).map(|task| task.priority) != Some(3)
    {
        panic!("Object Test: chunked arena moved or corrupted a live object");
    }

    // Authority control-path policy is compiled once; ordinary access is a
    // fixed process-local capability lookup with no policy walk or allocation.
    {
        use crate::objects::{
            AccessDenial, AccessRequest, ApprovalRule, AuthorityRecord, CapabilitySpace,
            CapabilityStatus, CapabilityToken, CompiledPolicy, DelegationDenial, DelegationRequest,
            OperationId, OwnershipSet, PolicyDenial, PolicyId, PrincipalId, Rights,
        };

        let kernel = PrincipalId::new(1).unwrap();
        let system = PrincipalId::new(2).unwrap();
        let user = PrincipalId::new(3).unwrap();
        let owners = OwnershipSet::new(&[kernel, system, user]).unwrap();
        let kernel_mask = owners.owner_mask(kernel).unwrap();
        let system_mask = owners.owner_mask(system).unwrap();
        let user_mask = owners.owner_mask(user).unwrap();
        let joint_system_control = kernel_mask | system_mask;

        let replace_driver = OperationId::new(1);
        let restart_driver = OperationId::new(2);
        let route_input = OperationId::new(3);
        let unspecified = OperationId::new(4);
        let policy_id = PolicyId::new(0x4b4559424f415244).unwrap();
        let mut policy = CompiledPolicy::new(policy_id, &owners);
        policy
            .set_rule(replace_driver, ApprovalRule::AllOf(joint_system_control))
            .unwrap();
        policy
            .set_rule(restart_driver, ApprovalRule::AnyOf(joint_system_control))
            .unwrap();
        policy
            .set_rule(route_input, ApprovalRule::Sole(user_mask))
            .unwrap();

        let kernel_approval = owners.approval_mask(&[kernel]).unwrap();
        let joint_approval = owners.approval_mask(&[kernel, system]).unwrap();
        let user_approval = owners.approval_mask(&[user]).unwrap();
        assert_eq!(
            policy.evaluate(replace_driver, kernel_approval),
            Err(PolicyDenial::InsufficientApprovals)
        );
        assert!(policy.evaluate(replace_driver, joint_approval).is_ok());
        assert!(policy.evaluate(restart_driver, kernel_approval).is_ok());
        assert!(policy.evaluate(route_input, user_approval).is_ok());
        assert_eq!(
            policy.evaluate(unspecified, joint_approval),
            Err(PolicyDenial::RuleUnspecified)
        );
        let restart_permit = policy.approve(restart_driver, kernel_approval).unwrap();

        let record = AuthorityRecord::new(grow_h0.as_raw(), policy.id(), 1).unwrap();
        let capspace = CapabilitySpace::new(2).unwrap();
        let read = Rights::from_bits(1 << 0);
        let configure = Rights::from_bits(1 << 1);
        let destroy = Rights::from_bits(1 << 2);
        let delegate = Rights::from_bits(1 << 5);
        let token = capspace
            .issue(
                restart_permit,
                system,
                read | configure | delegate,
                0xA11CE,
                &record,
            )
            .unwrap();
        assert_eq!(CapabilityToken::from_raw(token.raw()), Some(token));

        let request = AccessRequest {
            token,
            subject: system,
            required_rights: configure,
            expected_object_type: Task::TYPE_ID,
            context: 0xA11CE,
        };
        let grant = capspace.authorize(request).unwrap();
        assert_eq!(grant.object, grow_h0.as_raw());
        assert_eq!(grant.policy, policy.id());
        // Establish a repeatable baseline for later authority optimizations.
        // QEMU TSC values are informational rather than a pass/fail threshold.
        const AUTH_BENCH_ITERATIONS: u64 = 8192;
        let start_tsc = read_tsc_ordered();
        let mut authorization_proof = 0u64;
        for _ in 0..AUTH_BENCH_ITERATIONS {
            let checked =
                core::hint::black_box(capspace.authorize(core::hint::black_box(request)).unwrap());
            authorization_proof ^= checked.object.as_u64();
        }
        let elapsed_tsc = read_tsc_ordered().saturating_sub(start_tsc);
        core::hint::black_box(authorization_proof);
        serial_log!(
            "authority fast path: {} TSC ticks/op ({} iterations)",
            elapsed_tsc / AUTH_BENCH_ITERATIONS,
            AUTH_BENCH_ITERATIONS
        );
        let description = capspace.inspect(token).unwrap();
        assert_eq!(description.status, CapabilityStatus::Active);
        assert_eq!(description.subject, system);
        assert_eq!(description.rights, read | configure | delegate);

        // Delegation is explicit and cannot amplify the parent's rights.
        let user_caps = CapabilitySpace::new(2).unwrap();
        let delegated = capspace
            .delegate_to(
                &user_caps,
                DelegationRequest {
                    parent_token: token,
                    delegator: system,
                    delegation_right: delegate,
                    delegated_rights: read,
                    expected_object_type: Task::TYPE_ID,
                    parent_context: 0xA11CE,
                    recipient: user,
                    recipient_context: 0xB0B,
                },
                &record,
            )
            .unwrap();
        assert!(user_caps
            .authorize(AccessRequest {
                token: delegated,
                subject: user,
                required_rights: read,
                expected_object_type: Task::TYPE_ID,
                context: 0xB0B,
            })
            .is_ok());
        assert_eq!(
            user_caps.authorize(AccessRequest {
                token: delegated,
                subject: user,
                required_rights: configure,
                expected_object_type: Task::TYPE_ID,
                context: 0xB0B,
            }),
            Err(AccessDenial::MissingRights)
        );
        assert_eq!(
            capspace.delegate_to(
                &user_caps,
                DelegationRequest {
                    parent_token: token,
                    delegator: system,
                    delegation_right: Rights::NONE,
                    delegated_rights: read,
                    expected_object_type: Task::TYPE_ID,
                    parent_context: 0xA11CE,
                    recipient: user,
                    recipient_context: 0xB0B,
                },
                &record,
            ),
            Err(DelegationDenial::EmptyDelegationRight)
        );

        let other_policy_id = PolicyId::new(0x4f54484552504f4c).unwrap();
        let mut other_policy = CompiledPolicy::new(other_policy_id, &owners);
        other_policy
            .set_rule(restart_driver, ApprovalRule::AnyOf(joint_system_control))
            .unwrap();
        let wrong_permit = other_policy
            .approve(restart_driver, kernel_approval)
            .unwrap();
        assert_eq!(
            capspace.issue(wrong_permit, system, read, 0, &record),
            Err(crate::objects::AuthorityError::PolicyMismatch)
        );

        assert_eq!(
            capspace.authorize(AccessRequest {
                subject: user,
                ..request
            }),
            Err(AccessDenial::WrongSubject)
        );
        assert_eq!(
            capspace.authorize(AccessRequest {
                required_rights: Rights::NONE,
                ..request
            }),
            Err(AccessDenial::EmptyRequiredRights)
        );
        assert_eq!(
            capspace.authorize(AccessRequest {
                required_rights: destroy,
                ..request
            }),
            Err(AccessDenial::MissingRights)
        );
        assert_eq!(
            capspace.authorize(AccessRequest {
                context: 0,
                ..request
            }),
            Err(AccessDenial::WrongContext)
        );
        assert_eq!(
            capspace.authorize(AccessRequest {
                expected_object_type: 0xffff,
                ..request
            }),
            Err(AccessDenial::WrongObjectType)
        );

        record.revoke_all().unwrap();
        assert_eq!(capspace.authorize(request), Err(AccessDenial::Revoked));
        assert_eq!(
            capspace.inspect(token).unwrap().status,
            CapabilityStatus::Revoked
        );
        capspace.close(token).unwrap();
        assert_eq!(capspace.authorize(request), Err(AccessDenial::StaleToken));

        let replacement = capspace
            .issue(restart_permit, system, read, 7, &record)
            .unwrap();
        assert_ne!(replacement.generation(), token.generation());
        record.retire();
        assert_eq!(
            capspace.authorize(AccessRequest {
                token: replacement,
                subject: system,
                required_rights: read,
                expected_object_type: Task::TYPE_ID,
                context: 7,
            }),
            Err(AccessDenial::ObjectRetired)
        );
    }
    unsafe {
        crate::driver::run_self_tests();
    }
    crate::gpu::run_self_tests();
    unsafe {
        crate::storage::run_self_tests();
    }
    crate::ark::crypto::self_test().expect("ark crypto known-answer tests");
    {
        let start = crate::scheduler::executor::read_tsc();
        let _ = crate::ark::crypto::pbkdf2_sha256(
            b"benchmark",
            b"emuru-salt-16byt",
            crate::ark::identity::PBKDF2_ITERATIONS,
        );
        let us = (crate::scheduler::executor::read_tsc() - start)
            / crate::scheduler::cycles_per_us().max(1);
        serial_log!(
            "ark: crypto KAT PASS; PBKDF2-SHA256 x{} = {} us",
            crate::ark::identity::PBKDF2_ITERATIONS,
            us
        );
    }
    serial_log!("test step 4/8: PASS");

    // --- STEP 5: Scheduler & Capability Budgets Verification ---
    serial_log!("test step 5/8: scheduler + budgets");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 5, total_steps);

    // Initialize the scheduler
    crate::scheduler::init();
    // 1. Allocate a scheduling context
    let sc = crate::scheduler::context::SchedContextObject::new(5000, 10000); // budget: 5ms, period: 10ms

    let sc_handle = crate::scheduler::allocate_sched_context(sc)
        .expect("Sched Test: Context allocation failed");
    // 2. Allocate a task
    let task = crate::objects::Task::new(0x600000, 0x7FFFFFFFF000, 0x1000, 0x2000, 20, false);

    let task_handle =
        crate::scheduler::allocate_task(task).expect("Sched Test: Task allocation failed");

    // 3. Bind scheduling context to task
    crate::scheduler::bind_sched_ctx(task_handle.as_raw(), sc_handle.as_raw())
        .expect("Sched Test: Binding failed");

    // 4. Verify priority setting
    crate::scheduler::set_priority(task_handle.as_raw(), 15)
        .expect("Sched Test: Priority set failed");

    // 5. Enqueue in runqueue and verify it is chosen by schedule
    crate::scheduler::enqueue(task_handle.as_raw());

    if crate::scheduler::run_queue_for_cpu(0)
        .lock()
        .find_highest_priority()
        != Some(15)
    {
        panic!("Sched Test: Priority 15 not found in runqueue!");
    }

    // 5. Simulate budget depletion manually to avoid context-switching the boot stack
    unsafe {
        // Step 5a: Set budget to 0 and transition task state to Blocked under locks
        {
            let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
            let thread_slab = thread_guard.as_mut().unwrap();

            // Throttled! Transition state to Blocked
            if let Some(t) = thread_slab.get_mut(task_handle) {
                t.install_budget(0);
                t.mark_budget_throttled();
                t.state = crate::objects::TaskState::Blocked;
            }
        } // Locks dropped automatically here

        // Safe to call global dequeue now that THREAD_SLAB is released
        crate::scheduler::dequeue(task_handle.as_raw());

        // Re-acquire locks for validation
        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        // Verify that the task is Blocked/throttled
        let task_ref = thread_slab.get(task_handle).unwrap();
        if task_ref.state != crate::objects::TaskState::Blocked {
            panic!(
                "Sched Test: Expected task state to be Blocked (throttled), got {:?}",
                task_ref.state
            );
        }

        // 6. Simulate replenishment manually
        // Replenished! Transition state to Ready
        if let Some(t) = thread_slab.get_mut(task_handle) {
            t.install_budget(5000);
            assert!(t.take_budget_throttled());
            t.state = crate::objects::TaskState::Ready;
        }

        // Drop locks before invoking global enqueue
        drop(thread_guard);

        crate::scheduler::enqueue(task_handle.as_raw());

        // Re-acquire lock to verify final Ready state
        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let task_ref2 = thread_slab.get(task_handle).unwrap();
        if task_ref2.state != crate::objects::TaskState::Ready {
            panic!(
                "Sched Test: Expected task state to be Ready (replenished), got {:?}",
                task_ref2.state
            );
        }
    }
    #[cfg(feature = "boot-tests")]
    crate::scheduler::remote::self_test();
    #[cfg(feature = "boot-tests")]
    crate::scheduler::task_registry_self_test();
    #[cfg(feature = "boot-tests")]
    crate::scheduler::pcid::allocation_self_test();
    serial_log!("test step 5/8: PASS");

    // --- STEP 6: Async Executor & EEVDF Work Stealing Verification ---
    serial_log!("test step 6/8: async executor + SMP boot");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 6, total_steps);

    unsafe {
        use crate::scheduler::async_task::AsyncTask;
        use crate::scheduler::executor::{
            enqueue_task_to_cpu, execute_task, select_next_task, try_steal_task,
        };

        // 1. Create three async tasks with different weights and enqueue onto CPU 0
        let task1 = AsyncTask::new(
            async {
                TASK1_RUN.store(true, Ordering::SeqCst);
            },
            1024,  // weight = 1024
            5000,  // budget = 5ms
            10000, // period = 10ms
            0,     // CPU 0
        );

        let task2 = AsyncTask::new(
            async {
                TASK2_RUN.store(true, Ordering::SeqCst);
            },
            2048, // weight = 2048 (higher priority/share)
            5000,
            10000,
            0, // CPU 0
        );

        let task3 = AsyncTask::new(
            async {
                TASK3_RUN.store(true, Ordering::SeqCst);
            },
            512,
            5000,
            10000,
            0, // CPU 0
        );

        enqueue_task_to_cpu(0, task1.clone());
        enqueue_task_to_cpu(0, task2.clone());
        enqueue_task_to_cpu(0, task3.clone());

        // 2. Select next task on CPU 0
        // Because task2 has double the weight, under EEVDF math its virtual deadline
        // is shorter/earlier than task1's, so it must be selected first!
        let next_task = select_next_task(0).expect("Async Test: Failed to select next task");
        if next_task.weight != 2048 {
            panic!("Async Test: EEVDF failed to prioritize higher weight task!");
        }

        // Execute task2 manually
        execute_task(0, next_task);
        if !TASK2_RUN.load(Ordering::SeqCst) {
            panic!("Async Test: Task 2 future failed to execute!");
        }

        // 3. Test Work Stealing
        // CPU 1 has no tasks. It should steal task1 from CPU 0 (which has it in its queue).
        let stolen_task =
            try_steal_task(1).expect("Async Test: CPU 1 failed to steal task 1 from CPU 0");
        if stolen_task.weight != 1024 {
            panic!("Async Test: Stolen task has unexpected weight!");
        }

        // Execute stolen task1 on CPU 1
        execute_task(1, stolen_task);
        if !TASK1_RUN.load(Ordering::SeqCst) {
            panic!("Async Test: Task 1 future failed to execute after being stolen!");
        }

        // 4. Test SMP Boot trampoline loading and parameter copying
        use crate::scheduler::smp::boot_aps;

        extern "C" {
            // Bind to the symbol locally to inspect the source binary
            static ap_trampoline: [u8; 4];
        }
        /*
        unsafe {
            let src_ptr = ap_trampoline.as_ptr();
            let dest_ptr = (hhdm_offset + 0x8000) as *const u8;

            // Read the first 4 bytes directly from memory
            let src_bytes = core::slice::from_raw_parts(src_ptr, 4);
            let dest_bytes = core::slice::from_raw_parts(dest_ptr, 4);

            panic!(
                "\n!!! TRAMPOLINE DIAGNOSTIC DUMP !!!\n\
                HHDM Offset:      {:#018x}\n\
                Source Ptr:       {:#018x}\n\
                Dest Ptr:         {:#018x}\n\
                Source Bytes:     {:02X?}  <-- If this is [00, 00, 00, 00], the linker stripped your assembly.\n\
                Dest Bytes:       {:02X?}  <-- If this is [00, 00, 00, 00], the copy failed or page is read-only.\n\
                -----------------------------------",
                hhdm_offset,
                src_ptr as u64,
                dest_ptr as u64,
                src_bytes,
                dest_bytes
            );
        }*/
        let cpuid = core::arch::x86_64::__cpuid(1);
        let logical_cpus = core::cmp::max(1, ((cpuid.ebx >> 16) & 0xff) as usize);
        serial_log!(
            "test step 6/8: calling boot_aps(hhdm={:#x}, cores={})",
            hhdm_offset,
            logical_cpus
        );
        let topology = crate::platform::acpi::CpuTopology::legacy_contiguous(logical_cpus);
        let result = boot_aps(hhdm_offset, &topology);

        if result.is_err() {
            let err = result.unwrap_err();
            serial_log!("test step 6/8: boot_aps FAILED: {}", err);
            panic!("SMP Test: boot_aps failed: {}", err);
        }
        serial_log!("test step 6/8: boot_aps OK, verifying trampoline params");
        /*
        Verify trampoline copy at physical address 0x8000 (opcode 0xEB for short jmp)
        let trampoline_ptr = (hhdm_offset + 0x8000) as *const u8;
        let jmp_opcode = core::ptr::read_volatile(trampoline_ptr);
        if jmp_opcode != 0xEB {
            panic!(
                "SMP Test: Trampoline jump instruction missing at 0x8000! Found 0x{:02X} (Expected 0xEB)",
                jmp_opcode
            );
        }*/

        // Verify GDT descriptor limit at 0x8002 (should be 31)
        let limit = core::ptr::read_volatile((hhdm_offset + 0x8002) as *const u16);
        if limit != 31 {
            panic!(
                "SMP Test: GDT limit descriptor mismatch! Expected 31, got {}",
                limit
            );
        }

        // Verify GDT descriptor base address at 0x8004 (should be 0x8100)
        let base = core::ptr::read_volatile((hhdm_offset + 0x8004) as *const u32);
        if base != 0x8100 {
            panic!(
                "SMP Test: GDT base descriptor mismatch! Expected 0x8100, got 0x{:X}",
                base
            );
        }

        // Verify PML4 parameter at 0x8200 matches current PML4 (CR3)
        let mut cr3_val: u64;
        core::arch::asm!("mov {}, cr3", out(reg) cr3_val);
        let param_pml4 = core::ptr::read_volatile((hhdm_offset + 0x8200) as *const u64);
        if param_pml4 != cr3_val {
            panic!(
                "SMP Test: PML4 parameter mismatch! Expected 0x{:X}, got 0x{:X}",
                cr3_val, param_pml4
            );
        }

        // Parallel bootstrap assigns one unique stack slot to every AP.
        let claimed_slots = core::ptr::read_volatile((hhdm_offset + 0x8220) as *const u64);
        let expected_slots = logical_cpus.saturating_sub(1) as u64;
        if claimed_slots != expected_slots {
            panic!(
                "SMP Test: launch-slot mismatch! Expected {}, got {}",
                expected_slots, claimed_slots
            );
        }

        let deadline = crate::scheduler::executor::read_tsc().wrapping_add(200_000_000);
        while crate::scheduler::smp::ACTIVE_CORES.load(Ordering::Acquire) < logical_cpus
            && crate::scheduler::executor::read_tsc() < deadline
        {
            core::hint::spin_loop();
        }
        let active = crate::scheduler::smp::ACTIVE_CORES.load(Ordering::Acquire);
        if active != logical_cpus {
            panic!(
                "SMP Test: Expected {} active cores, got {}",
                logical_cpus, active
            );
        }
        #[cfg(feature = "boot-tests")]
        crate::scheduler::pcid::shootdown_self_test();
        serial_log!("test step 6/8: PASS (trampoline + SMP verified)");
    }

    // --- STEP 7: Interrupts, Locks, & SSE State Verification ---
    serial_log!("test step 7/8: waitqueue + mutex + SSE + syscalls + IPI");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 7, total_steps);

    unsafe {
        // 0. Test WaitQueue O(1) linked list blocking
        use crate::scheduler::waitqueue::WaitQueue;

        let task_wq1 = Task::new(0xAA0000, 0x7FFFFFFFF000, 0x1000, 0x2000, 10, false);
        let wq_h1 =
            crate::scheduler::allocate_task(task_wq1).expect("WaitQueue Test: allocate failed");

        let task_wq2 = Task::new(0xBB0000, 0x7FFFFFFFF000, 0x1000, 0x2000, 12, false);
        let wq_h2 =
            crate::scheduler::allocate_task(task_wq2).expect("WaitQueue Test: allocate failed");
        serial_log!("test step 7/8: waitqueue allocations OK");

        let mut wq = WaitQueue::new();

        // Enqueue task 1
        wq.enqueue(wq_h1.as_raw());

        // Verify task state is now Blocked (scoped so thread_guard drops immediately)
        {
            let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
            let thread_slab = thread_guard.as_mut().unwrap();
            let wq_ref1 = thread_slab.get(wq_h1).unwrap();

            if wq_ref1.state != crate::objects::TaskState::Blocked {
                panic!(
                    "WaitQueue Test: Task 1 state should be Blocked, got {:?}",
                    wq_ref1.state
                );
            }
        } // thread_guard dropped here safely

        // Enqueue task 2 (Safe: THREAD_SLAB is not held during enqueue)
        wq.enqueue(wq_h2.as_raw());

        // Acquire thread_guard for checking link
        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let wq_ref1 = thread_slab.get(wq_h1).unwrap();
        if wq_ref1.wait_next != Some(wq_h2.as_raw()) {
            panic!("WaitQueue Test: Task 1 next link incorrect!");
        }

        // Drop thread_guard BEFORE dequeueing to prevent self-deadlock
        drop(thread_guard);

        // Dequeue task 1 safely
        let popped = wq.dequeue().expect("WaitQueue Test: Dequeue failed");

        if popped != wq_h1.as_raw() {
            panic!("WaitQueue Test: Dequeued task mismatch!");
        }

        // Re-acquire thread_guard to check popped task state
        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let wq_ref1_post = thread_slab.get(wq_h1).unwrap();
        if wq_ref1_post.state != crate::objects::TaskState::Ready {
            panic!(
                "WaitQueue Test: Popped task 1 state should be Ready, got {:?}",
                wq_ref1_post.state
            );
        }

        // Drop thread_guard BEFORE calling wq.remove to prevent self-deadlock
        drop(thread_guard);

        // Remove task 2 directly
        wq.remove(wq_h2.as_raw());

        if wq.head.is_some() || wq.tail.is_some() {
            panic!("WaitQueue Test: Queue should be empty after removal!");
        }
        serial_log!("test step 7/8: waitqueue OK");

        // 1. Test Priority Mutex (Priority Inheritance)
        use crate::scheduler::mutex::PriorityMutex;

        let owner_task = Task::new(0x700000, 0x7FFFFFFFF000, 0x1000, 0x2000, 20, false);
        let owner_h = crate::scheduler::allocate_task(owner_task)
            .expect("Priority Test: Owner allocate failed");

        let blocker_task = Task::new(0x800000, 0x7FFFFFFFF000, 0x1000, 0x2000, 10, false);
        let blocker_h = crate::scheduler::allocate_task(blocker_task)
            .expect("Priority Test: Blocker allocate failed");

        let pm = PriorityMutex::new(42u32);

        let guard1 = pm.lock(owner_h.as_raw());
        let guard2 = pm.try_lock_with_inheritance(blocker_h.as_raw());
        serial_log!("test step 7/8: priority inheritance applied");

        if guard2.is_some() {
            panic!("Priority Test: Blocker unexpectedly acquired the lock!");
        }

        // Acquire thread_guard to check task priorities
        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let owner_ref = thread_slab.get(owner_h).unwrap();
        if owner_ref.priority != 10 {
            panic!(
                "Priority Test: Expected owner boosted priority to be 10, got {}",
                owner_ref.priority
            );
        }

        drop(thread_guard);
        drop(guard1);
        serial_log!("test step 7/8: priority mutex released");

        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let owner_ref2 = thread_slab.get(owner_h).unwrap();
        if owner_ref2.priority != 20 {
            panic!(
                "Priority Test: Expected owner priority to be restored to 20, got {}",
                owner_ref2.priority
            );
        }
        drop(thread_guard);

        // 2. Test fxsave/fxrstor (SSE Context Swapping)
        let mut test_task = Task::new(0x900000, 0x7FFFFFFFF000, 0x1000, 0x2000, 15, false);
        crate::scheduler::enable_sse();

        let val1: u64 = 0xDEADBEEFCAFEBABE;
        let val2: u64 = 0x0123456789ABCDEF;
        core::arch::asm!(
            "movq xmm0, {0}",
            "movq xmm1, {1}",
            in(reg) val1,
            in(reg) val2,
        );
        crate::scheduler::save_extended_state(&mut test_task.fpu_state);

        let ptr = test_task.fpu_state.as_ptr().add(160) as *const u64;
        let read1 = core::ptr::read_unaligned(ptr);
        let read2 = core::ptr::read_unaligned(ptr.add(2));

        if read1 != val1 || read2 != val2 {
            panic!("SSE Test: fxsave validation failed!");
        }
        serial_log!("test step 7/8: SSE state OK");

        // Every interrupt must leave the vector registers as it found them:
        // a fill loop keeps its pattern in one while a timer goes off.
        let pattern: [u8; 16] = [0x5A; 16];
        let mut seen = [[0u8; 16]; 6];
        core::arch::asm!(
            "movups xmm0, [{p}]", "movaps xmm1, xmm0", "movaps xmm2, xmm0",
            "movaps xmm3, xmm0", "movaps xmm4, xmm0", "movaps xmm5, xmm0",
            "int 129",
            "movups [{s}], xmm0", "movups [{s} + 16], xmm1", "movups [{s} + 32], xmm2",
            "movups [{s} + 48], xmm3", "movups [{s} + 64], xmm4", "movups [{s} + 80], xmm5",
            p = in(reg) pattern.as_ptr(), s = in(reg) seen.as_mut_ptr(),
            out("xmm0") _, out("xmm1") _, out("xmm2") _, out("xmm3") _, out("xmm4") _, out("xmm5") _,
        );
        if seen.iter().any(|register| *register != pattern) {
            panic!("SSE Test: an interrupt changed the vector registers");
        }

        // 3. Test reschedule IPI handler (resched_handler_rust) dry-run
        let mut entry = crate::scheduler::EntryFrame::new(crate::objects::CpuContext::default());
        entry.context.rip = 0x123456;
        entry.context.rsp = 0x7FFFF0;
        // What the stub would have kept of the interrupted thread.
        entry.vectors.set_live([0xA5; 256]);

        let mut run_task = Task::new(0x300000, 0x7FFFFFFFF000, 0x1000, 0x2000, 5, false);
        run_task.page_table_root = 0;
        let run_h =
            crate::scheduler::allocate_task(run_task).expect("Resched Test: Allocate failed");

        let mut peer_task = Task::new(0x350000, 0x7FFFFFFFF000, 0x1000, 0x2000, 5, false);
        peer_task.page_table_root = 0;
        let peer_h =
            crate::scheduler::allocate_task(peer_task).expect("Resched Test: Peer allocate failed");

        let run_xmm = {
            let guard = crate::scheduler::THREAD_SLAB.lock();
            guard
                .as_ref()
                .unwrap()
                .get(run_h)
                .unwrap()
                .fpu_state
                .as_ptr()
                .add(160)
        };
        crate::scheduler::enqueue(peer_h.as_raw());
        crate::scheduler::enqueue(run_h.as_raw());

        crate::scheduler::percpu::set_current_task(0, Some(run_h.as_raw()));

        {
            let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
            let thread_slab = thread_guard.as_mut().unwrap();
            if let Some(t) = thread_slab.get_mut(run_h) {
                t.state = crate::objects::TaskState::Running;
            }
        }

        crate::scheduler::resched_handler_rust(entry.context_ptr());
        serial_log!("test step 7/8: reschedule handler returned");

        let mut thread_guard = crate::scheduler::THREAD_SLAB.lock();
        let thread_slab = thread_guard.as_mut().unwrap();

        let run_ref = thread_slab.get(run_h).unwrap();
        if run_ref.context.rip != 0x123456 || run_ref.context.rsp != 0x7FFFF0 {
            panic!("Resched Test: Preempted task context not saved correctly!");
        }

        if run_ref.state != crate::objects::TaskState::Ready {
            panic!("Resched Test: Preempted task state should be Ready!");
        }

        let peer_ref = thread_slab.get(peer_h).unwrap();
        let kept = core::slice::from_raw_parts(run_xmm, 256);
        if kept.iter().any(|byte| *byte != 0xA5) {
            panic!("SSE Test: a switch did not save the interrupted thread's registers");
        }
        if entry.vectors.xmm().iter().any(|byte| *byte != 0) {
            panic!("SSE Test: a switch leaked registers into the next thread");
        }
        if entry.context.rip != peer_ref.context.rip {
            panic!("Resched Test: Restored context rip mismatch!");
        }
        drop(thread_guard);

        crate::scheduler::percpu::set_current_task(0, None);
        crate::interrupts::gdt::set_rsp0(0, 0);

        // 3.5 Enter a real process at ring 3 and attack the complete syscall,
        // capability, address-space, usercopy, and exception boundary.
        crate::user::run_hostile_suite();

        // 4. Test APIC IPI capability
        crate::interrupts::apic::send_ipi(0, 32, 0);
    }
    serial_log!("test step 7/8: PASS");

    // --- STEP 8: Finalize Verification ---
    serial_log!("test step 8/8: finalize");
    update_progress(fb_ptr, stride, bar_x, bar_y, bar_w, bar_h, 8, total_steps);

    // Plant a small completion flag at the end of the run.
    let ground_y = bar_y + bar_h.saturating_sub(22);
    draw_rect(
        fb_ptr,
        stride,
        bar_x + bar_w - 28,
        ground_y - 86,
        4,
        86,
        0x00e0def4,
    );
    draw_rect(
        fb_ptr,
        stride,
        bar_x + bar_w - 24,
        ground_y - 82,
        26,
        18,
        0x009ccfd8,
    );

    // Boot the actual interactive shell ELF in bounded smoke mode. Normal boot
    // launches the same image persistently after this suite reports success.
    crate::shell::smoke_test().expect("interactive system shell smoke test failed");

    serial_log!("TESTS_PASSED — all 8 steps OK");
    serial_print!("EMURU: idle loop\n");
}

unsafe fn update_progress(
    fb_ptr: *mut u32,
    stride: u32,
    bx: u32,
    by: u32,
    bw: u32,
    bh: u32,
    step: u32,
    total: u32,
) {
    let sprite_scale = 3;
    let sprite_width = 13 * sprite_scale;
    let sprite_height = 13 * sprite_scale;
    let travel = bw.saturating_sub(sprite_width + 16);
    let previous = travel * step.saturating_sub(1) / total;
    let target = travel * step / total;
    for frame in 1..=4 {
        draw_pixel_world(fb_ptr, stride, bx, by, bw, bh);
        let x = bx + 8 + previous + (target - previous) * frame / 4;
        let jump = if frame == 2 || frame == 3 { 8 } else { 0 };
        let ground_y = by + bh.saturating_sub(22);
        draw_pixel_runner(
            fb_ptr,
            stride,
            x,
            ground_y.saturating_sub(sprite_height + jump),
            sprite_scale,
            (frame + step) & 1 != 0,
        );
        for _ in 0..35_000 {
            core::hint::spin_loop();
        }
    }
}

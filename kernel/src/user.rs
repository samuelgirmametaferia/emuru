//! Minimal ring-3 image builder and hostile boundary tests.

use crate::interrupts::gdt::{USER_CODE_SELECTOR, USER_DATA_SELECTOR};
use crate::memory::UserCopyError;
use crate::objects::{CpuContext, ProcessState, USER_ADDRESS_BASE};
use crate::process::CreatedProcess;
use alloc::vec::Vec;

const CODE_ADDRESS: u64 = USER_ADDRESS_BASE;
const STACK_ADDRESS: u64 = USER_ADDRESS_BASE + 0x2000;
const MESSAGE_OFFSET: usize = 0x200;
const FAULT_OFFSET: usize = 0x300;
const FLOOD_COUNT: u32 = 10_000;
const INTERRUPT_SPIN_COUNT: u32 = 50_000_000;

fn emit_imm64(code: &mut Vec<u8>, opcode: [u8; 2], value: u64) {
    code.extend_from_slice(&opcode);
    code.extend_from_slice(&value.to_le_bytes());
}

fn emit_exit_with_rax(code: &mut Vec<u8>) {
    code.extend_from_slice(&[0x48, 0x89, 0xc7]); // mov rdi, rax (exit status)
    code.extend_from_slice(&[0x31, 0xf6]); // xor esi, esi
    code.extend_from_slice(&[0x31, 0xd2]); // xor edx, edx
    code.extend_from_slice(&[0x45, 0x31, 0xd2]); // xor r10d, r10d
    code.extend_from_slice(&[0x45, 0x31, 0xc0]); // xor r8d, r8d
    code.extend_from_slice(&[0x45, 0x31, 0xc9]); // xor r9d, r9d
    code.extend_from_slice(&[0x31, 0xc0]); // xor eax, eax
    code.extend_from_slice(&[0x0f, 0x05]); // syscall
    code.extend_from_slice(&[0x0f, 0x0b]); // ud2: exit must not return
}

fn console_program_with_token(
    created: CreatedProcess,
    token: crate::objects::CapabilityToken,
    pointer: u64,
    length: usize,
) -> Vec<u8> {
    let mut code = Vec::new();
    emit_imm64(
        &mut code,
        [0x48, 0xb8],
        crate::interrupts::syscall::SYSCALL_CONSOLE_WRITE,
    );
    emit_imm64(&mut code, [0x48, 0xbf], token.raw());
    emit_imm64(
        &mut code,
        [0x48, 0xbe],
        crate::process::CONSOLE_WRITE_OPERATION as u64,
    );
    emit_imm64(&mut code, [0x48, 0xba], crate::process::CONSOLE_WRITE_RIGHT);
    emit_imm64(&mut code, [0x49, 0xba], pointer);
    emit_imm64(&mut code, [0x49, 0xb8], length as u64);
    emit_imm64(&mut code, [0x49, 0xb9], created.principal.get());
    code.extend_from_slice(&[0x0f, 0x05]);
    emit_exit_with_rax(&mut code);
    code
}

fn console_program(created: CreatedProcess, pointer: u64, length: usize) -> Vec<u8> {
    console_program_with_token(created, created.console, pointer, length)
}

fn display_program_with_token(
    created: CreatedProcess,
    token: crate::objects::CapabilityToken,
    pointer: u64,
    length: usize,
) -> Vec<u8> {
    let mut code = Vec::new();
    emit_imm64(
        &mut code,
        [0x48, 0xb8],
        crate::interrupts::syscall::SYSCALL_DISPLAY_SUBMIT,
    );
    emit_imm64(&mut code, [0x48, 0xbf], token.raw());
    emit_imm64(
        &mut code,
        [0x48, 0xbe],
        crate::display::DISPLAY_SUBMIT_OPERATION as u64,
    );
    emit_imm64(
        &mut code,
        [0x48, 0xba],
        crate::display::DISPLAY_SUBMIT_RIGHT,
    );
    emit_imm64(&mut code, [0x49, 0xba], pointer);
    emit_imm64(&mut code, [0x49, 0xb8], length as u64);
    emit_imm64(&mut code, [0x49, 0xb9], created.principal.get());
    code.extend_from_slice(&[0x0f, 0x05]);
    emit_exit_with_rax(&mut code);
    code
}

fn service_program_with_token(
    created: CreatedProcess,
    syscall: u64,
    token: crate::objects::CapabilityToken,
    operation: u64,
    rights: u64,
    pointer: u64,
    length: usize,
) -> Vec<u8> {
    let mut code = Vec::new();
    emit_imm64(&mut code, [0x48, 0xb8], syscall);
    emit_imm64(&mut code, [0x48, 0xbf], token.raw());
    emit_imm64(&mut code, [0x48, 0xbe], operation);
    emit_imm64(&mut code, [0x48, 0xba], rights);
    emit_imm64(&mut code, [0x49, 0xba], pointer);
    emit_imm64(&mut code, [0x49, 0xb8], length as u64);
    emit_imm64(&mut code, [0x49, 0xb9], created.principal.get());
    code.extend_from_slice(&[0x0f, 0x05]);
    emit_exit_with_rax(&mut code);
    code
}

fn flood_program() -> Vec<u8> {
    let mut code = Vec::new();
    code.extend_from_slice(&[0x41, 0xbc]); // mov r12d, count
    code.extend_from_slice(&FLOOD_COUNT.to_le_bytes());
    code.extend_from_slice(&[0xb8, 0xff, 0xff, 0x00, 0x00]); // mov eax, 65535
    code.extend_from_slice(&[0x0f, 0x05]); // syscall
    code.extend_from_slice(&[0x41, 0xff, 0xcc]); // dec r12d
    code.extend_from_slice(&[0x75, 0xf4]); // jnz loop (-12)
    code.extend_from_slice(&[0x31, 0xff]); // xor edi, edi
    code.extend_from_slice(&[0x31, 0xf6, 0x31, 0xd2]);
    code.extend_from_slice(&[0x45, 0x31, 0xd2, 0x45, 0x31, 0xc0, 0x45, 0x31, 0xc9]);
    code.extend_from_slice(&[0x31, 0xc0, 0x0f, 0x05, 0x0f, 0x0b]);
    code
}

fn interrupt_return_program() -> Vec<u8> {
    let mut code = Vec::new();
    code.extend_from_slice(&[0x41, 0xbc]); // mov r12d, count
    code.extend_from_slice(&INTERRUPT_SPIN_COUNT.to_le_bytes());
    code.extend_from_slice(&[0x41, 0xff, 0xcc, 0x75, 0xfb]); // dec r12d; jnz -5
    code.extend_from_slice(&[0x31, 0xff, 0x31, 0xf6, 0x31, 0xd2]);
    code.extend_from_slice(&[0x45, 0x31, 0xd2, 0x45, 0x31, 0xc0, 0x45, 0x31, 0xc9]);
    code.extend_from_slice(&[0x31, 0xc0, 0x0f, 0x05, 0x0f, 0x0b]);
    code
}

unsafe fn install_code(created: CreatedProcess, bytes: &[u8], offset: usize) {
    assert!(offset + bytes.len() <= 4096);
    crate::process::with_address_space_mut(created.address_space, |space| {
        let physical = space
            .translate_user(CODE_ADDRESS, crate::objects::UserAccess::Read)
            .expect("user test: code page disappeared");
        let destination =
            (crate::memory::vmm::get_hhdm_offset() + physical + offset as u64) as *mut u8;
        core::ptr::copy_nonoverlapping(bytes.as_ptr(), destination, bytes.len());
    })
    .expect("user test: invalid address-space handle");
}

unsafe fn run_at_with_flags(created: CreatedProcess, entry: u64, rflags: u64) -> u64 {
    let mut kernel_cr3: u64;
    core::arch::asm!("mov {}, cr3", out(reg) kernel_cr3, options(nomem, nostack, preserves_flags));
    let cpu = crate::scheduler::percpu::cpu_id();
    crate::process::set_current(cpu, Some(created.process));
    crate::process::mark_running();
    // This standalone process is not yet represented by a scheduler Task, so
    // it deliberately uses the CPU's permanent privileged transition stack.
    crate::interrupts::gdt::set_rsp0(cpu, 0);
    crate::process::with_address_space_mut(created.address_space, |space| space.switch_to())
        .expect("user test: address-space switch failed");
    let context = CpuContext {
        rip: entry,
        cs: USER_CODE_SELECTOR as u64,
        rflags,
        rsp: STACK_ADDRESS + 4096 - 16,
        ss: USER_DATA_SELECTOR as u64,
        ..CpuContext::default()
    };
    let result = crate::interrupts::syscall::enter_user(&context);
    crate::serial_log!("ring3 recovery: result={:#x}", result);
    crate::scheduler::pcid::switch_to(kernel_cr3);
    crate::process::set_current(cpu, None);
    result
}

unsafe fn run_at(created: CreatedProcess, entry: u64) -> u64 {
    run_at_with_flags(created, entry, 0x2)
}

/// Boots a real ring-3 process, exercises its authorized console capability,
/// then attacks every boundary that the syscall and usercopy paths expose.
pub unsafe fn run_hostile_suite() {
    let created = crate::process::create().expect("user test: process creation failed");
    let shell_caps = crate::process::issue_system_shell_capabilities(created)
        .expect("user test: shell capability setup failed");
    assert_eq!(crate::display::lease_holder(), Some(created.pid));
    assert!(
        crate::display::acquire_lease(created.pid + 1).is_err(),
        "user test: second compositor acquired an active display lease"
    );
    let (code_frame, _stack_frame) =
        crate::process::with_address_space_mut(created.address_space, |space| {
            let code = space
                .map_new_user_page(CODE_ADDRESS, false, true)
                .expect("user test: code mapping failed");
            let stack = space
                .map_new_user_page(STACK_ADDRESS, true, false)
                .expect("user test: stack mapping failed");
            (code, stack)
        })
        .expect("user test: address-space lookup failed");
    core::hint::black_box(code_frame);

    let message = b"hello from Emuru ring 3 through an authorized console capability\n";
    let hello = console_program(created, CODE_ADDRESS + MESSAGE_OFFSET as u64, message.len());
    install_code(created, &hello, 0);
    install_code(created, message, MESSAGE_OFFSET);
    let result = run_at(created, CODE_ADDRESS);
    assert_eq!(
        result,
        message.len() as u64,
        "user test: authorized console write failed"
    );
    assert_eq!(
        crate::process::state(created.process),
        Some(ProcessState::Exited(result))
    );

    // Writable stack succeeds in both directions. Read-only executable code and
    // kernel/out-of-window pointers are rejected before any copy occurs.
    crate::process::with_address_space_mut(created.address_space, |space| {
        crate::memory::copy_to_user(space, STACK_ADDRESS, b"usercopy").unwrap();
        let mut copied = [0u8; 8];
        crate::memory::copy_from_user(space, &mut copied, STACK_ADDRESS).unwrap();
        assert_eq!(&copied, b"usercopy");
        assert_eq!(
            crate::memory::copy_to_user(space, CODE_ADDRESS, b"x"),
            Err(UserCopyError::PermissionDenied),
        );
        assert!(crate::memory::copy_from_user(space, &mut copied, u64::MAX - 3).is_err());
        let mut untouched = [0xa5u8; 8];
        assert!(
            crate::memory::copy_from_user(space, &mut untouched, STACK_ADDRESS + 4092,).is_err()
        );
        assert_eq!(
            untouched, [0xa5u8; 8],
            "failed preflight partially copied user data"
        );
    })
    .unwrap();

    let invalid = console_program(created, USER_ADDRESS_BASE + 0x10_0000, 8);
    install_code(created, &invalid, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-14i64) as u64,
        "invalid user pointer accepted"
    );

    let wrong_type = crate::process::issue_wrong_type_test_capability(created)
        .expect("user test: wrong-type capability setup failed");
    let wrong_type_program = console_program_with_token(
        created,
        wrong_type,
        CODE_ADDRESS + MESSAGE_OFFSET as u64,
        message.len(),
    );
    install_code(created, &wrong_type_program, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted by console syscall",
    );

    crate::process::close_capability(created.process, created.console).unwrap();
    let stale = console_program(created, CODE_ADDRESS + MESSAGE_OFFSET as u64, message.len());
    install_code(created, &stale, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "stale capability accepted"
    );

    // The new display boundary must reject malformed lists after successful
    // authority and user-range checks, and must reject wrong/stale object caps
    // before interpreting any payload bytes.
    let malformed_display = display_program_with_token(
        created,
        shell_caps.display,
        CODE_ADDRESS + MESSAGE_OFFSET as u64,
        message.len(),
    );
    install_code(created, &malformed_display, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-22i64) as u64,
        "malformed display list accepted",
    );
    let wrong_display = display_program_with_token(
        created,
        wrong_type,
        CODE_ADDRESS + MESSAGE_OFFSET as u64,
        message.len(),
    );
    install_code(created, &wrong_display, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted by display syscall",
    );
    let wrong_input = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_INPUT_READ,
        wrong_type,
        crate::input::INPUT_READ_OPERATION as u64,
        crate::input::INPUT_READ_RIGHT,
        STACK_ADDRESS,
        8,
    );
    install_code(created, &wrong_input, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted by input syscall",
    );
    let wrong_ark = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_ARK_REQUEST,
        wrong_type,
        crate::ark::ARK_REQUEST_OPERATION as u64,
        crate::ark::ARK_REQUEST_RIGHT,
        STACK_ADDRESS,
        64,
    );
    install_code(created, &wrong_ark, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted by ark syscall",
    );

    // Pipe operations reject wrong types, inaccessible user buffers, and stale
    // generations before touching the bounded ring buffer.
    let wrong_pipe = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_PIPE_IO,
        wrong_type,
        crate::ipc::PIPE_READ_OPERATION as u64,
        crate::ipc::PIPE_READ_RIGHT,
        STACK_ADDRESS,
        8,
    );
    install_code(created, &wrong_pipe, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted by pipe syscall",
    );
    let pipe_peer = crate::process::create().expect("user test: pipe peer creation failed");
    let (pipe_read, _pipe_write) =
        crate::ipc::create_for_processes(created.process, pipe_peer.process)
            .expect("user test: pipe creation failed");
    let invalid_pipe_pointer = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_PIPE_IO,
        pipe_read,
        crate::ipc::PIPE_READ_OPERATION as u64,
        crate::ipc::PIPE_READ_RIGHT,
        USER_ADDRESS_BASE + 0x10_0000,
        8,
    );
    install_code(created, &invalid_pipe_pointer, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-14i64) as u64,
        "invalid pipe buffer accepted",
    );
    crate::process::close_capability(created.process, pipe_read).unwrap();
    let stale_pipe = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_PIPE_IO,
        pipe_read,
        crate::ipc::PIPE_READ_OPERATION as u64,
        crate::ipc::PIPE_READ_RIGHT,
        STACK_ADDRESS,
        8,
    );
    install_code(created, &stale_pipe, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "stale pipe capability accepted",
    );

    // Root namespace and FileHandleObject are distinct types. The open path
    // validates user memory before parsing a descriptor and rejects stale root
    // tokens without consulting ObjectFS.
    let invalid_open_pointer = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_FILE_IO,
        shell_caps.root_namespace,
        crate::fs_service::FS_OPEN_OPERATION as u64,
        crate::fs_service::ROOT_OPEN_RIGHT,
        USER_ADDRESS_BASE + 0x10_0000,
        core::mem::size_of::<crate::fs_service::FileOpenRequest>(),
    );
    install_code(created, &invalid_open_pointer, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-14i64) as u64,
        "invalid file-open descriptor accepted",
    );
    let wrong_file_handle = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_FILE_IO,
        wrong_type,
        crate::fs_service::FS_READ_OPERATION as u64,
        crate::fs_service::FILE_READ_RIGHT,
        STACK_ADDRESS,
        core::mem::size_of::<crate::fs_service::FileIoRequest>(),
    );
    install_code(created, &wrong_file_handle, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "wrong object type accepted as FileHandleObject",
    );
    crate::process::close_capability(created.process, shell_caps.root_namespace).unwrap();
    let stale_root = service_program_with_token(
        created,
        crate::interrupts::syscall::SYSCALL_FILE_IO,
        shell_caps.root_namespace,
        crate::fs_service::FS_OPEN_OPERATION as u64,
        crate::fs_service::ROOT_OPEN_RIGHT,
        STACK_ADDRESS,
        core::mem::size_of::<crate::fs_service::FileOpenRequest>(),
    );
    install_code(created, &stale_root, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "stale root namespace capability accepted",
    );
    crate::process::close_capability(created.process, shell_caps.display).unwrap();
    assert_eq!(crate::display::lease_holder(), None);
    let stale_display = display_program_with_token(
        created,
        shell_caps.display,
        CODE_ADDRESS + MESSAGE_OFFSET as u64,
        message.len(),
    );
    install_code(created, &stale_display, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        (-13i64) as u64,
        "stale capability accepted by display syscall",
    );

    let flood = flood_program();
    install_code(created, &flood, 0);
    assert_eq!(
        run_at(created, CODE_ADDRESS),
        0,
        "syscall flood destabilized process"
    );

    // Exercise an actual hardware interrupt from CPL3 and IRET back to the
    // same user context. Scheduler selection is disabled only for this bounded
    // test so the timer handler validates the interrupt frame without choosing
    // one of the harness's synthetic tasks.
    let irq_return = interrupt_return_program();
    install_code(created, &irq_return, 0);
    let ticks_before = crate::interrupts::get_system_ticks();
    let preemption_was_enabled = crate::scheduler::preemption_enabled();
    crate::scheduler::set_preemption_enabled(false);
    let irq_result = run_at_with_flags(created, CODE_ADDRESS, 0x202);
    crate::scheduler::set_preemption_enabled(preemption_was_enabled);
    let ticks_after = crate::interrupts::get_system_ticks();
    assert_eq!(irq_result, 0, "user IRQ-return workload failed");
    assert!(
        ticks_after > ticks_before,
        "ring-3 timer interrupt was not observed"
    );

    install_code(created, &[0x0f, 0x0b], FAULT_OFFSET); // hostile UD2 crash
    let fault_result = run_at(created, CODE_ADDRESS + FAULT_OFFSET as u64);
    assert_eq!(
        fault_result >> 48 & 0x7fff,
        6,
        "user crash was not contained as #UD"
    );
    assert!(matches!(
        crate::process::state(created.process),
        Some(ProcessState::Faulted { vector: 6, .. })
    ));
    crate::serial_log!(
        "ring3 hostile suite: PASS (IRQ return, invalid/forbidden memory, stale/wrong-type display/input/ark/pipe/file caps, malformed display, {} syscalls, crash containment)",
        FLOOD_COUNT
    );
}

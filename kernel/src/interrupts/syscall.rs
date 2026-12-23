// interrupts/syscall.rs

use crate::objects::CpuContext;
use alloc::vec;

core::arch::global_asm!(
    r#"
.global syscall_entry
syscall_entry:
    swapgs
    // Save user stack pointer into per-CPU scratch storage (CpuLocal offset 0)
    mov qword ptr gs:[0], rsp
    // Load kernel stack top from per-CPU storage (CpuLocal offset 8)
    mov rsp, qword ptr gs:[8]
    // Construct CpuContext on the kernel stack matching the expected layout
    // Push iret-like fields: ss, rsp, rflags, cs, rip
    push 0x1B
    push qword ptr gs:[0]
    push r11
    push 0x23
    push rcx
    push 0
    // Push general purpose registers matching CpuRegisters layout
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov r12, rsp
    mov rcx, r12
    // Room for the `VectorFrame` the scheduler fills if this call returns into
    // another thread. A system call destroys its own caller's vector registers
    // by contract, so nothing is saved here and the kernel's values are wiped.
    and rsp, -16
    sub rsp, 304
    mov qword ptr [rsp + 288], 0
    call syscall_dispatcher_rust
    cmp qword ptr [rsp + 288], 0
    jne 2f
    pxor xmm0, xmm0; pxor xmm1, xmm1; pxor xmm2, xmm2
    pxor xmm3, xmm3; pxor xmm4, xmm4; pxor xmm5, xmm5
    jmp 3f
2:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movaps xmm\n, [rsp + 32 + 16 * \n]
    .endr
3:
    mov rsp, r12
    // Restore general purpose registers. A scheduled exit may replace this
    // context with another ring-3 task; the initial production runtime always
    // retains init/emsh as that recovery target.
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    add rsp, 8
    test byte ptr [rsp + 8], 3
    jz 1f
    swapgs
    // SYSRET is several times cheaper than IRETQ and restores exactly RCX to
    // RIP and R11 to RFLAGS, which is what a returning system call has in
    // them. A context that was interrupted rather than entered by SYSCALL has
    // not, and takes the general path; so do trap/resume flags and an RIP
    // that SYSRET would fault on in ring 0.
    cmp rcx, qword ptr [rsp]
    jne 1f
    cmp r11, qword ptr [rsp + 16]
    jne 1f
    cmp qword ptr [rsp + 8], 0x23
    jne 1f
    cmp qword ptr [rsp + 32], 0x1B
    jne 1f
    test r11d, 0x10100
    jnz 1f
    push rcx
    shr rcx, 47
    pop rcx
    jnz 1f
    mov rsp, qword ptr [rsp + 24]
    sysretq
1:
    iretq

.global enter_user_context
enter_user_context:
    // Preserve the kernel ABI frame for the synchronous test/process launcher.
    pushfq
    // Win64 also makes RSI/RDI nonvolatile; preserve every kernel ABI register
    // that the supplied user context is allowed to replace.
    push rbx; push rbp; push rdi; push rsi; push r12; push r13; push r14; push r15
    mov qword ptr gs:[24], rsp
    mov qword ptr gs:[32], 0
    mov rdx, rcx
    push qword ptr [rdx + 160]
    push qword ptr [rdx + 152]
    push qword ptr [rdx + 144]
    push qword ptr [rdx + 136]
    push qword ptr [rdx + 128]
    mov r15, [rdx + 0];  mov r14, [rdx + 8];  mov r13, [rdx + 16];
    mov r12, [rdx + 24]; mov r11, [rdx + 32]; mov r10, [rdx + 40];
    mov r9, [rdx + 48];  mov r8, [rdx + 56];  mov rbp, [rdx + 64];
    mov rdi, [rdx + 72]; mov rsi, [rdx + 80]; mov rcx, [rdx + 96];
    mov rbx, [rdx + 104]; mov rax, [rdx + 112]
    mov rdx, [rdx + 88]
    swapgs
    iretq

.global user_return_trampoline
user_return_trampoline:
    mov rsp, qword ptr gs:[24]
    mov rax, qword ptr gs:[32]
    pop r15; pop r14; pop r13; pop r12; pop rsi; pop rdi; pop rbp; pop rbx
    popfq
    ret
"#
);

extern "C" {
    fn syscall_entry();
    fn enter_user_context(context: *const CpuContext) -> u64;
    fn user_return_trampoline();
}

/// Configure CPU Model Specific Registers (MSRs) to enable high-performance user privilege syscalls.
pub unsafe fn syscall_init() {
    // SYSRET loads CS from bits 63:48 plus 16 and SS from the same plus 8. Intel
    // forces ring 3 into both selectors; AMD takes SS as it is given here, so
    // the 3 has to be in it, or the next interrupt's IRETQ faults on SS 0x18.
    let star_val: u64 = ((0x10u64 | 3) << 48) | (0x08u64 << 32);
    let lstar_val: u64 = syscall_entry as *const () as u64;
    let fmask_val: u64 = (1 << 8) | (1 << 9) | (1 << 10) | (1 << 18);

    // Write to STAR MSR
    core::arch::asm!(
        "wrmsr",
        in("ecx") 0xC0000081u32,
        in("eax") (star_val as u32),
        in("edx") ((star_val >> 32) as u32),
        options(nostack, preserves_flags)
    );

    // Write to LSTAR MSR (Entry point for 64-bit syscalls)
    core::arch::asm!(
        "wrmsr",
        in("ecx") 0xC0000082u32,
        in("eax") (lstar_val as u32),
        in("edx") ((lstar_val >> 32) as u32),
        options(nostack, preserves_flags)
    );

    // Write to FMASK MSR
    core::arch::asm!(
        "wrmsr",
        in("ecx") 0xC0000084u32,
        in("eax") (fmask_val as u32),
        in("edx") ((fmask_val >> 32) as u32),
        options(nostack, preserves_flags)
    );

    // Enable SCE (System Call Extension) bit in EFER MSR (0xC0000080)
    let efer_msr = 0xC0000080u32;
    let mut efer_low: u32;
    let mut efer_high: u32;
    core::arch::asm!("rdmsr", in("ecx") efer_msr, out("eax") efer_low, out("edx") efer_high, options(nostack, preserves_flags));
    efer_low |= 1; // Set SCE bit
    core::arch::asm!("wrmsr", in("ecx") efer_msr, in("eax") efer_low, in("edx") efer_high, options(nostack, preserves_flags));
}

/// Enters a fully specified ring-3 context and returns when the process exits or
/// a contained user exception redirects through `user_return_trampoline`.
pub unsafe fn enter_user(context: &CpuContext) -> u64 {
    enter_user_context(context as *const _)
}

pub unsafe fn return_current_user_to_kernel(ctx: &mut CpuContext, exit_code: u64) {
    let cpu_id = crate::scheduler::percpu::cpu_id();
    crate::scheduler::smp::set_user_exit_code(cpu_id, exit_code);
    ctx.rip = user_return_trampoline as *const () as u64;
    ctx.cs = crate::interrupts::gdt::KERNEL_CODE_SELECTOR as u64;
    ctx.rflags = 0x2;
    ctx.ss = crate::interrupts::gdt::KERNEL_DATA_SELECTOR as u64;
}

/// Dynamically sets the kernel stack top for syscall handler usage on the current CPU core.
pub unsafe fn set_kernel_stack(stack_top: u64) {
    core::arch::asm!(
        "mov qword ptr gs:[8], {0}",
        in(reg) stack_top,
        options(nostack, preserves_flags)
    );
}

pub const SYSCALL_EXIT: u64 = 0;
pub const SYSCALL_CONSOLE_WRITE: u64 = 1;
pub const SYSCALL_DISPLAY_SUBMIT: u64 = 2;
pub const SYSCALL_INPUT_READ: u64 = 3;
pub const SYSCALL_ARK_REQUEST: u64 = 4;
pub const SYSCALL_PROCESS_CONTROL: u64 = 5;
pub const SYSCALL_PIPE_IO: u64 = 6;
pub const SYSCALL_FILE_IO: u64 = 7;
pub const SYSCALL_CAPABILITY_CLOSE: u64 = 8;
pub const SYSCALL_SURFACE_CONTROL: u64 = 9;
pub const SYSCALL_WAITSET_CONTROL: u64 = 10;
pub const SYSCALL_TRACE_CONTROL: u64 = 11;
/// Desktop-era syscalls use `rdi = operation, rsi = argument,
/// r10 = request pointer, r8 = request length`.
pub const SYSCALL_RAYLEIGH: u64 = 12;
pub const SYSCALL_WINDOW: u64 = 13;
pub const SYSCALL_MEMORY: u64 = 14;
pub const SYSCALL_TIME: u64 = 15;
pub const SYSCALL_SYSTEM: u64 = 16;
pub const MAX_SYSCALL_BUFFER: usize = 4096;
/// Network: rdi token, rsi operation, rdx required rights, r10 buffer,
/// r8 length, r9 principal (the pipe/file convention).
pub const SYSCALL_NETWORK: u64 = 17;
pub const SYSCALL_TOPIC: u64 = 18;
pub const NET_INFO_OPERATION: u8 = 1;
pub const NET_CONNECT_OPERATION: u8 = 2;
pub const NET_SEND_OPERATION: u8 = 3;
pub const NET_RECV_OPERATION: u8 = 4;
pub const NET_CLOSE_OPERATION: u8 = 5;
pub const NET_STATUS_OPERATION: u8 = 6;
pub const NET_WAIT_OPERATION: u8 = 7;
pub const NET_LISTEN_OPERATION: u8 = 8;
pub const NET_ACCEPT_OPERATION: u8 = 9;
/// Sleeps on a listener, as `NET_WAIT_OPERATION` does on a connection.
pub const NET_WAIT_ACCEPT_OPERATION: u8 = 10;
const ERR_NET_UNREACHABLE: u64 = (-101i64) as u64;
const ERR_NOT_CONNECTED: u64 = (-107i64) as u64;
const MAX_FILE_TRANSFER: usize = 128 * 1024;
/// Directory listings: up to 512 records of 140 bytes.
const MAX_LIST_BYTES: usize = 512 * 140;

/// Ark guard check for a file operation by the current process.
/// `/system/ark` is never reachable; other paths follow their nearest guard.
fn guard_path(path: &str, ops: u32) -> Result<(), u64> {
    if ops == 0 {
        return Ok(());
    }
    if let Some(agent) = crate::process::current_agent() {
        if !agent.permits_path(path, ops) {
            return Err(ERR_PERMISSION);
        }
    }
    let identity = crate::process::current_identity().ok_or(ERR_PERMISSION)?;
    let approvals = identity.approvals();
    let mut bit = 1u32;
    while bit <= ops {
        if ops & bit != 0 {
            if let Err(guard) = crate::ark::identity::check(path, bit, &approvals) {
                crate::ark::identity::audit(
                    identity.session,
                    identity.pid,
                    false,
                    &alloc::format!(
                        "{} {} (guard {})",
                        match bit {
                            1 => "read",
                            2 => "write",
                            4 => "create",
                            _ => "delete",
                        },
                        path,
                        guard
                    ),
                );
                return Err(ERR_PERMISSION);
            }
        }
        bit <<= 1;
    }
    Ok(())
}

const ERR_UNKNOWN_SYSCALL: u64 = (-38i64) as u64;
const ERR_INVALID_ARGUMENT: u64 = (-22i64) as u64;
const ERR_PERMISSION: u64 = (-13i64) as u64;
const ERR_BAD_ADDRESS: u64 = (-14i64) as u64;
const ERR_WOULD_BLOCK: u64 = (-11i64) as u64;
const ERR_BROKEN_PIPE: u64 = (-32i64) as u64;

/// Explicit syscall ABI:
///
/// `rax=number, rdi=capability, rsi=operation, rdx=required rights,
/// r10=user buffer, r8=length, r9=authenticated principal`.
///
/// Ends the current process after a capability-authorised termination.
pub unsafe fn terminate_current_killed(ctx_ptr: *mut CpuContext) {
    crate::process::mark_killed();
    let cpu_id = crate::scheduler::percpu::cpu_id();
    if crate::scheduler::current_task_is_process_thread(cpu_id) {
        crate::scheduler::terminate_current_from_context(cpu_id, ctx_ptr);
    } else {
        return_current_user_to_kernel(&mut *ctx_ptr, crate::process::KILLED_STATUS);
    }
}

/// No argument is inferred from object type or from the user address.
#[no_mangle]
pub unsafe extern "C" fn syscall_dispatcher_rust(ctx_ptr: *mut CpuContext) {
    let ctx = &mut *ctx_ptr;
    crate::scheduler::percpu::note_kernel_entry();
    if crate::process::teardown_pending() {
        crate::process::run_deferred_teardown();
    }
    if crate::process::take_current_termination() {
        terminate_current_killed(ctx_ptr);
        return;
    }
    let syscall_number = ctx.rax;
    let _syscall_trace = crate::trace::PairGuard::new(
        crate::trace::Event::SyscallEnter,
        crate::trace::Event::SyscallExit,
        syscall_number,
    );
    match ctx.rax {
        SYSCALL_EXIT => {
            // Exit is authority over the current process itself.  Its unused
            // capability/operation/buffer fields must still be explicitly zero.
            if ctx.rsi != 0 || ctx.rdx != 0 || ctx.r10 != 0 || ctx.r8 != 0 || ctx.r9 != 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let exit_code = ctx.rdi;
            if exit_code != 0 {
                crate::serial_log!("user process exited with status={:#x}", exit_code);
            }
            #[cfg(feature = "syscall-trace")]
            crate::serial_log!("user exit syscall: code={:#x}", exit_code);
            crate::process::mark_exited(exit_code);
            let cpu_id = crate::scheduler::percpu::cpu_id();
            if crate::scheduler::current_task_is_process_thread(cpu_id) {
                crate::scheduler::terminate_current_from_context(cpu_id, ctx_ptr);
            } else {
                return_current_user_to_kernel(ctx, exit_code);
            }
        }
        SYSCALL_CONSOLE_WRITE => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length == 0 || length > MAX_SYSCALL_BUFFER || ctx.rdx == 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let mut buffer = [0u8; MAX_SYSCALL_BUFFER];
            let result = crate::process::with_current_access(|process, space| {
                crate::process::authorize_console(
                    process,
                    token,
                    subject,
                    ctx.rsi as u8,
                    crate::objects::Rights::from_bits(ctx.rdx),
                )
                .map_err(|_| ERR_PERMISSION)?;
                crate::memory::copy_from_user(space, &mut buffer[..length], ctx.r10)
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                // UTF-8 validation is part of the console object contract. In
                // production the console capability is a diagnostic sink, not
                // a second synchronous renderer: normal applications write to
                // their pipe and emsh renders that output once. Mirroring every
                // write to serial + firmware framebuffer made a one-byte write
                // trigger a complete display update.
                let message =
                    core::str::from_utf8(&buffer[..length]).map_err(|_| ERR_INVALID_ARGUMENT)?;
                #[cfg(feature = "console-trace")]
                {
                    crate::serial_print!("{}", message);
                    if let Some(console) = crate::interrupts::GLOBAL_CONSOLE.as_mut() {
                        let color = fb_console::engine::ConsoleColor::WHITE;
                        console.log_kernel_output(message, color);
                        console.update_display();
                    }
                    crate::serial_log!("user console syscall: wrote {} bytes", length);
                }
                #[cfg(not(feature = "console-trace"))]
                let _ = message;
                Ok::<u64, u64>(length as u64)
            });
            ctx.rax = match result {
                Some(Ok(written)) => written,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_DISPLAY_SUBMIT => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length < crate::display::DISPLAY_HEADER_SIZE
                || length > crate::display::MAX_DISPLAY_LIST_BYTES
                || ctx.rdx == 0
            {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }

            // Authorization deliberately precedes usercopy so an untrusted
            // caller cannot use this service as a mapped-address oracle.
            let mut buffer = vec![0u8; length];
            let result = crate::process::with_current_access(|process, space| {
                crate::process::authorize_display(
                    process,
                    token,
                    subject,
                    ctx.rsi as u8,
                    crate::objects::Rights::from_bits(ctx.rdx),
                )
                .map_err(|_| ERR_PERMISSION)?;
                crate::memory::copy_from_user(space, &mut buffer, ctx.r10)
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                crate::display::submit(&buffer).map_err(|error| match error {
                    crate::display::DisplayError::QueueFull => ERR_WOULD_BLOCK,
                    _ => ERR_INVALID_ARGUMENT,
                })
            });
            ctx.rax = match result {
                Some(Ok(frame_id)) => frame_id,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_INPUT_READ => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length == 0 || length > crate::input::MAX_INPUT_READ || ctx.rdx == 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let mut bytes = [0u8; crate::input::MAX_INPUT_READ];
            let result = crate::process::with_current_access(|process, space| {
                crate::process::authorize_input(
                    process,
                    token,
                    subject,
                    ctx.rsi as u8,
                    crate::objects::Rights::from_bits(ctx.rdx),
                )
                .map_err(|_| ERR_PERMISSION)?;
                crate::memory::validate_user_range(
                    space,
                    ctx.r10,
                    length,
                    crate::objects::UserAccess::Write,
                )
                .map_err(|_| ERR_BAD_ADDRESS)?;
                let count = crate::input::read(&mut bytes[..length]);
                if count == 0 {
                    return Ok::<u64, u64>(0);
                }
                crate::memory::copy_to_user(space, ctx.r10, &bytes[..count])
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                Ok::<u64, u64>(count as u64)
            });
            ctx.rax = match result {
                Some(Ok(count)) => count,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
            if ctx.rax > 0 && ctx.rax < (1u64 << 63) {
                crate::trace::input_delivered(ctx.rax as usize);
            }
            // INPUT_READ blocks until a byte arrives; INPUT_EVENT polls and
            // returns 0 so a caller can interleave other work (the console
            // drains its shell between keystrokes).
            if ctx.rax == 0
                && ctx.rsi as u8 != crate::input::INPUT_EVENT_OPERATION
                && crate::input::park_current(ctx_ptr)
            {
                return;
            }
        }
        SYSCALL_ARK_REQUEST => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length < 32 || length > crate::ark::MAX_ARK_BUFFER || ctx.rdx == 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let result = crate::process::with_current_access(|process, space| {
                crate::process::authorize_ark(
                    process,
                    token,
                    subject,
                    ctx.rsi as u8,
                    crate::objects::Rights::from_bits(ctx.rdx),
                )
                .map_err(|_| ERR_PERMISSION)?;
                crate::memory::validate_user_range(
                    space,
                    ctx.r10,
                    length,
                    crate::objects::UserAccess::Write,
                )
                .map_err(|_| ERR_BAD_ADDRESS)?;
                let mut request = alloc::vec![0u8; length];
                crate::memory::copy_from_user(space, &mut request, ctx.r10)
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                Ok::<alloc::vec::Vec<u8>, u64>(request)
            });
            let request = match result {
                Some(Ok(request)) => request,
                Some(Err(error)) => {
                    ctx.rax = error;
                    return;
                }
                None => {
                    ctx.rax = ERR_PERMISSION;
                    return;
                }
            };
            // The broker runs outside the process pin: password derivation
            // takes a few hundred milliseconds and must not hold any lock.
            let (Some(handle), Some(caller)) = (
                crate::process::current_handle(),
                crate::process::current_identity(),
            ) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let outcome = match crate::ark::broker::parse(&request) {
                Some(parsed) => crate::ark::broker::execute(&parsed, caller, handle),
                None => crate::ark::broker::Outcome {
                    status: crate::ark::broker::ERR_INVALID,
                    text: alloc::string::String::from(
                        "ark: malformed request (version 2 expected)",
                    ),
                },
            };
            let mut reply = alloc::vec![0u8; length];
            let text = outcome.text.as_bytes();
            let n = core::cmp::min(text.len(), length.saturating_sub(8));
            reply[..4].copy_from_slice(&outcome.status.to_le_bytes());
            reply[4..8].copy_from_slice(&(n as u32).to_le_bytes());
            reply[8..8 + n].copy_from_slice(&text[..n]);
            let copied = crate::process::with_current_access(|_, space| {
                crate::memory::copy_to_user(space, ctx.r10, &reply).map_err(|_| ERR_BAD_ADDRESS)
            });
            ctx.rax = match copied {
                Some(Ok(())) => outcome.status as i64 as u64,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_WAITSET_CONTROL => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            let mask = ctx.r10;
            if mask == 0 || ctx.r8 != 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let required_bits = match operation {
                crate::waitset::WAIT_OPERATION | crate::waitset::POLL_OPERATION
                    if ctx.rdx == crate::waitset::WAIT_RIGHT =>
                {
                    crate::waitset::WAIT_RIGHT
                }
                crate::waitset::SIGNAL_OPERATION if ctx.rdx == crate::waitset::SIGNAL_RIGHT => {
                    crate::waitset::SIGNAL_RIGHT
                }
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            let authorized = crate::process::with_current_access(|process, _space| {
                process
                    .capabilities
                    .authorize(crate::objects::AccessRequest {
                        token,
                        subject,
                        required_rights: crate::objects::Rights::from_bits(required_bits),
                        expected_object_type: crate::objects::TYPE_ID_WAIT_SET,
                        context: process.pid,
                    })
                    .map(|grant| grant.object)
                    .map_err(|_| ERR_PERMISSION)
            });
            let handle = match authorized {
                Some(Ok(handle)) => handle,
                Some(Err(error)) => {
                    ctx.rax = error;
                    return;
                }
                None => {
                    ctx.rax = ERR_PERMISSION;
                    return;
                }
            };
            match operation {
                crate::waitset::SIGNAL_OPERATION => {
                    ctx.rax = crate::waitset::signal(handle, mask).unwrap_or(ERR_INVALID_ARGUMENT);
                }
                crate::waitset::POLL_OPERATION => {
                    ctx.rax =
                        crate::waitset::poll(handle, mask, true).unwrap_or(ERR_INVALID_ARGUMENT);
                }
                crate::waitset::WAIT_OPERATION => {
                    let ready = crate::waitset::poll(handle, mask, true).unwrap_or(0);
                    if ready != 0 {
                        ctx.rax = ready;
                    } else if crate::waitset::park(handle, mask, ctx_ptr).unwrap_or(false) {
                        return;
                    } else {
                        ctx.rax = 0;
                    }
                }
                _ => unreachable!(),
            }
        }
        SYSCALL_TRACE_CONTROL => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            let required = match operation {
                crate::trace::EXPORT_SNAPSHOT | crate::trace::EXPORT_CPU_COUNT => {
                    crate::ark::TRACE_READ_RIGHT
                }
                crate::trace::EXPORT_MARK_BEGIN | crate::trace::EXPORT_MARK_END => {
                    crate::ark::TRACE_MARK_RIGHT
                }
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            if ctx.rdx != required {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let authorized = crate::process::with_current_access(|process, _| {
                crate::process::authorize_ark(
                    process,
                    token,
                    subject,
                    operation,
                    crate::objects::Rights::from_bits(required),
                )
                .map_err(|_| ERR_PERMISSION)
            });
            if !matches!(authorized, Some(Ok(()))) {
                ctx.rax = ERR_PERMISSION;
                return;
            }
            if operation == crate::trace::EXPORT_CPU_COUNT {
                if ctx.r8 != 0 || ctx.r10 != 0 {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                } else {
                    ctx.rax = crate::trace::CPUS as u64;
                }
                return;
            }
            if operation == crate::trace::EXPORT_MARK_BEGIN
                || operation == crate::trace::EXPORT_MARK_END
            {
                if ctx.r8 != 0 {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                crate::trace::record(
                    if operation == crate::trace::EXPORT_MARK_BEGIN {
                        crate::trace::Event::CommandBegin
                    } else {
                        crate::trace::Event::CommandEnd
                    },
                    ctx.r10,
                );
                ctx.rax = 0;
                return;
            }
            let header_bytes = core::mem::size_of::<crate::trace::ExportHeader>();
            let record_bytes = core::mem::size_of::<crate::trace::Record>();
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length < header_bytes || length > MAX_SYSCALL_BUFFER {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let mut header = crate::trace::ExportHeader::default();
            let mut records = [crate::trace::Record::default(); crate::trace::MAX_EXPORT_RECORDS];
            let result = crate::process::with_current_access(|_, space| {
                let header_input =
                    core::slice::from_raw_parts_mut(&mut header as *mut _ as *mut u8, header_bytes);
                crate::memory::copy_from_user(space, header_input, ctx.r10)
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                if header.version != crate::trace::EXPORT_VERSION
                    || header.record_size as usize != record_bytes
                    || header.cpu as usize >= crate::trace::CPUS
                {
                    return Err(ERR_INVALID_ARGUMENT);
                }
                let capacity =
                    ((length - header_bytes) / record_bytes).min(crate::trace::MAX_EXPORT_RECORDS);
                let after = if header.after_sequence == u64::MAX {
                    // The incremental helper's sentinel is one before sequence zero.
                    u64::MAX
                } else {
                    header.after_sequence
                };
                let (count, next, dropped) = crate::trace::snapshot_since(
                    header.cpu as usize,
                    after,
                    &mut records[..capacity],
                );
                header.next_sequence = next;
                header.count = count as u32;
                header.dropped = dropped.min(u32::MAX as u64) as u32;
                let header_output =
                    core::slice::from_raw_parts(&header as *const _ as *const u8, header_bytes);
                crate::memory::copy_to_user(space, ctx.r10, header_output)
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                if count != 0 {
                    let output = core::slice::from_raw_parts(
                        records.as_ptr() as *const u8,
                        count * record_bytes,
                    );
                    crate::memory::copy_to_user(space, ctx.r10 + header_bytes as u64, output)
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                }
                Ok(header_bytes as u64 + count as u64 * record_bytes as u64)
            });
            ctx.rax = match result {
                Some(Ok(bytes)) => bytes,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_PROCESS_CONTROL => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            if operation == crate::init::PROCESS_KILL_OPERATION {
                // The token is a process-control capability naming the target:
                // termination is ordinary capability use, not a pid lookup.
                ctx.rax = if ctx.rdx != crate::init::PROCESS_CONTROL_TERMINATE_RIGHT {
                    ERR_INVALID_ARGUMENT
                } else {
                    match crate::process::current_handle()
                        .ok_or("no current process")
                        .and_then(|holder| {
                            crate::process::authorize_control(holder, token, ctx.rdx)
                        })
                        .and_then(crate::process::request_termination)
                    {
                        Ok(()) => 0,
                        Err(_) => ERR_PERMISSION,
                    }
                };
                return;
            }
            if operation == crate::init::PROCESS_PIPE_OPERATION {
                if ctx.rdx != crate::init::PROCESS_SPAWN_RIGHT || ctx.r8 != 16 {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let authorized = crate::process::with_current_access(|process, space| {
                    crate::process::authorize_process_control(
                        process,
                        token,
                        subject,
                        operation,
                        crate::objects::Rights::from_bits(crate::init::PROCESS_SPAWN_RIGHT),
                    )
                    .map_err(|_| ERR_PERMISSION)?;
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        16,
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)
                });
                if !matches!(authorized, Some(Ok(()))) {
                    ctx.rax = authorized.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                    return;
                }
                let Some(current) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                let Ok((read, write)) = crate::ipc::create_for_processes(current, current) else {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                };
                let mut tokens = [0u8; 16];
                tokens[..8].copy_from_slice(&read.raw().to_le_bytes());
                tokens[8..].copy_from_slice(&write.raw().to_le_bytes());
                let copied = crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, &tokens)
                        .map_err(|_| ERR_BAD_ADDRESS)
                });
                ctx.rax = match copied {
                    Some(Ok(())) => 0,
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
                return;
            }
            let required = match operation {
                crate::init::PROCESS_SPAWN_OPERATION
                    if ctx.rdx == crate::init::PROCESS_SPAWN_RIGHT =>
                {
                    crate::objects::Rights::from_bits(crate::init::PROCESS_SPAWN_RIGHT)
                }
                crate::init::PROCESS_WAIT_OPERATION
                    if ctx.rdx == crate::init::PROCESS_WAIT_RIGHT =>
                {
                    crate::objects::Rights::from_bits(crate::init::PROCESS_WAIT_RIGHT)
                }
                crate::init::PROCESS_REAP_OPERATION
                    if ctx.rdx == crate::init::PROCESS_WAIT_RIGHT =>
                {
                    crate::objects::Rights::from_bits(crate::init::PROCESS_WAIT_RIGHT)
                }
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            let request_size = core::mem::size_of::<crate::init::SpawnRequest>();
            if ctx.r8 as usize != request_size {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let mut request_bytes = [0u8; core::mem::size_of::<crate::init::SpawnRequest>()];
            let checked = crate::process::with_current_access(|process, space| {
                crate::process::authorize_process_control(
                    process, token, subject, operation, required,
                )
                .map_err(|_| ERR_PERMISSION)?;
                crate::memory::validate_user_range(
                    space,
                    ctx.r10,
                    request_size,
                    crate::objects::UserAccess::Write,
                )
                .map_err(|_| ERR_BAD_ADDRESS)?;
                crate::memory::copy_from_user(space, &mut request_bytes[..request_size], ctx.r10)
                    .map_err(|_| ERR_BAD_ADDRESS)
            });
            if !matches!(checked, Some(Ok(()))) {
                ctx.rax = checked.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                return;
            }
            let mut request = core::ptr::read_unaligned(
                request_bytes.as_ptr() as *const crate::init::SpawnRequest
            );
            if request.version != crate::init::SPAWN_REQUEST_VERSION {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            if operation == crate::init::PROCESS_SPAWN_OPERATION {
                let Some(parent) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                if let Err(error) = crate::init::spawn(parent, &mut request) {
                    crate::serial_log!("spawn rejected: {}", error);
                    // A right the parent does not hold is a permission error,
                    // so callers can attenuate (drop it) and retry.
                    ctx.rax = if error.contains("denied") || error.contains("outside authorized") {
                        ERR_PERMISSION
                    } else {
                        ERR_INVALID_ARGUMENT
                    };
                    return;
                }
                core::ptr::write_unaligned(
                    request_bytes.as_mut_ptr() as *mut crate::init::SpawnRequest,
                    request,
                );
                let copied = crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, &request_bytes[..request_size])
                        .map_err(|_| ERR_BAD_ADDRESS)
                });
                ctx.rax = match copied {
                    Some(Ok(())) => request.pid,
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
            } else if operation == crate::init::PROCESS_WAIT_OPERATION {
                let Some(parent) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                let cpu_id = crate::scheduler::percpu::cpu_id();
                let Some(task) = crate::scheduler::percpu::current_task(cpu_id) else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                match crate::process::register_waiter(parent, request.pid, task) {
                    Ok(crate::process::WaitRegistration::Complete(result)) => ctx.rax = result,
                    Ok(crate::process::WaitRegistration::Registered) => {
                        if crate::scheduler::block_current_from_context(cpu_id, ctx_ptr).is_err() {
                            ctx.rax = ERR_INVALID_ARGUMENT;
                        }
                    }
                    Err(_) => ctx.rax = ERR_PERMISSION,
                }
            } else {
                let Some(parent) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                ctx.rax = if crate::process::reap_child(parent, request.pid).is_ok() {
                    0
                } else {
                    ERR_PERMISSION
                };
            }
        }
        SYSCALL_PIPE_IO => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            let required_bits = match operation {
                crate::ipc::PIPE_READ_OPERATION if ctx.rdx == crate::ipc::PIPE_READ_RIGHT => {
                    crate::ipc::PIPE_READ_RIGHT
                }
                crate::ipc::PIPE_WRITE_OPERATION if ctx.rdx == crate::ipc::PIPE_WRITE_RIGHT => {
                    crate::ipc::PIPE_WRITE_RIGHT
                }
                crate::ipc::PIPE_WAIT_OPERATION if ctx.rdx == crate::ipc::PIPE_READ_RIGHT => {
                    crate::ipc::PIPE_READ_RIGHT
                }
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            if operation == crate::ipc::PIPE_WAIT_OPERATION {
                // r8 = timeout in microseconds. Returns 1 when readable now;
                // otherwise parks until a pipe changes or the timeout, and
                // returns 0: the caller re-checks either way.
                let ready = crate::process::with_current_access(|process, _| {
                    let grant = process
                        .capabilities
                        .authorize(crate::objects::AccessRequest {
                            token,
                            subject,
                            required_rights: crate::objects::Rights::from_bits(required_bits),
                            expected_object_type: crate::objects::TYPE_ID_PIPE,
                            context: process.pid,
                        })
                        .map_err(|_| ERR_PERMISSION)?;
                    crate::ipc::readable(grant.object)
                        .map(|ready| (ready, grant.object))
                        .map_err(|_| ERR_BROKEN_PIPE)
                });
                match ready {
                    Some(Ok((true, _))) => ctx.rax = 1,
                    Some(Ok((false, pipe))) => crate::ipc::wait(ctx_ptr, pipe, ctx.r8),
                    Some(Err(error)) => ctx.rax = error,
                    None => ctx.rax = ERR_PERMISSION,
                }
                return;
            }
            let Ok(length) = usize::try_from(ctx.r8) else {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            };
            if length == 0 || length > MAX_SYSCALL_BUFFER {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let mut bytes = [0u8; MAX_SYSCALL_BUFFER];
            let result = crate::process::with_current_access(|process, space| {
                let grant = process
                    .capabilities
                    .authorize(crate::objects::AccessRequest {
                        token,
                        subject,
                        required_rights: crate::objects::Rights::from_bits(required_bits),
                        expected_object_type: crate::objects::TYPE_ID_PIPE,
                        context: process.pid,
                    })
                    .map_err(|_| ERR_PERMISSION)?;
                if operation == crate::ipc::PIPE_WRITE_OPERATION {
                    crate::memory::copy_from_user(space, &mut bytes[..length], ctx.r10)
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                    crate::ipc::write(grant.object, &bytes[..length]).map_err(|error| match error {
                        crate::objects::IpcError::WouldBlock => ERR_WOULD_BLOCK,
                        crate::objects::IpcError::Closed => ERR_BROKEN_PIPE,
                        _ => ERR_INVALID_ARGUMENT,
                    })
                } else {
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        length,
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                    let count =
                        crate::ipc::read(grant.object, &mut bytes[..length]).map_err(|error| {
                            match error {
                                crate::objects::IpcError::WouldBlock => ERR_WOULD_BLOCK,
                                crate::objects::IpcError::Closed => ERR_BROKEN_PIPE,
                                _ => ERR_INVALID_ARGUMENT,
                            }
                        })?;
                    crate::memory::copy_to_user(space, ctx.r10, &bytes[..count])
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                    Ok(count)
                }
            });
            ctx.rax = match result {
                Some(Ok(count)) => count as u64,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_FILE_IO => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            if operation == crate::fs_service::FS_OPEN_OPERATION {
                if ctx.rdx != crate::fs_service::ROOT_OPEN_RIGHT
                    || ctx.r8 as usize != core::mem::size_of::<crate::fs_service::FileOpenRequest>()
                {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let mut bytes = [0u8; core::mem::size_of::<crate::fs_service::FileOpenRequest>()];
                let checked = crate::process::with_current_access(|process, space| {
                    process
                        .capabilities
                        .authorize(crate::objects::AccessRequest {
                            token,
                            subject,
                            required_rights: crate::objects::Rights::from_bits(
                                crate::fs_service::ROOT_OPEN_RIGHT,
                            ),
                            expected_object_type: crate::objects::TYPE_ID_ROOT_NAMESPACE,
                            context: process.pid,
                        })
                        .map_err(|_| ERR_PERMISSION)?;
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        bytes.len(),
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                    crate::memory::copy_from_user(space, &mut bytes, ctx.r10)
                        .map_err(|_| ERR_BAD_ADDRESS)
                });
                if !matches!(checked, Some(Ok(()))) {
                    ctx.rax = checked.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                    return;
                }
                let mut request = core::ptr::read_unaligned(
                    bytes.as_ptr() as *const crate::fs_service::FileOpenRequest
                );
                if request.version != 1
                    || request.reserved != 0
                    || request.path_length == 0
                    || request.path_length as usize > request.path.len()
                {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let Ok(path) = core::str::from_utf8(&request.path[..request.path_length as usize])
                else {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                };
                let Some(process) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                let mut guarded = 0;
                if request.flags & crate::fs_service::OPEN_READ != 0 {
                    guarded |= crate::ark::identity::OP_READ;
                }
                if request.flags
                    & (crate::fs_service::OPEN_WRITE | crate::fs_service::OPEN_TRUNCATE)
                    != 0
                {
                    guarded |= crate::ark::identity::OP_WRITE;
                }
                if request.flags & crate::fs_service::OPEN_CREATE != 0
                    && !crate::storage::runtime::exists(path)
                {
                    guarded |= crate::ark::identity::OP_CREATE;
                }
                if let Err(error) = guard_path(path, guarded) {
                    ctx.rax = error;
                    return;
                }
                let Ok(file_token) = crate::fs_service::open(process, path, request.flags) else {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                };
                request.file_capability = file_token.raw();
                core::ptr::write_unaligned(
                    bytes.as_mut_ptr() as *mut crate::fs_service::FileOpenRequest,
                    request,
                );
                let copied = crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, &bytes).map_err(|_| ERR_BAD_ADDRESS)
                });
                ctx.rax = match copied {
                    Some(Ok(())) => file_token.raw(),
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
            } else {
                if matches!(
                    operation,
                    crate::fs_service::FS_LIST_OPERATION
                        | crate::fs_service::FS_MKDIR_OPERATION
                        | crate::fs_service::FS_IS_DIRECTORY_OPERATION
                        | crate::fs_service::FS_DELETE_OPERATION
                ) {
                    let required_right = if operation == crate::fs_service::FS_MKDIR_OPERATION
                        || operation == crate::fs_service::FS_DELETE_OPERATION
                    {
                        crate::fs_service::ROOT_CREATE_RIGHT
                    } else {
                        crate::fs_service::ROOT_LIST_RIGHT
                    };
                    if ctx.rdx != required_right
                        || ctx.r8 as usize
                            != core::mem::size_of::<crate::fs_service::NamespaceRequest>()
                    {
                        ctx.rax = ERR_INVALID_ARGUMENT;
                        return;
                    }
                    let mut request_bytes =
                        [0u8; core::mem::size_of::<crate::fs_service::NamespaceRequest>()];
                    let checked = crate::process::with_current_access(|process, space| {
                        process
                            .capabilities
                            .authorize(crate::objects::AccessRequest {
                                token,
                                subject,
                                required_rights: crate::objects::Rights::from_bits(required_right),
                                expected_object_type: crate::objects::TYPE_ID_ROOT_NAMESPACE,
                                context: process.pid,
                            })
                            .map_err(|_| ERR_PERMISSION)?;
                        crate::memory::copy_from_user(space, &mut request_bytes, ctx.r10)
                            .map_err(|_| ERR_BAD_ADDRESS)
                    });
                    if !matches!(checked, Some(Ok(()))) {
                        ctx.rax = checked.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                        return;
                    }
                    let request = core::ptr::read_unaligned(
                        request_bytes.as_ptr() as *const crate::fs_service::NamespaceRequest
                    );
                    if request.version != 1
                        || request.flags != 0
                        || request.reserved != 0
                        || request.path_length == 0
                        || request.path_length as usize > request.path.len()
                    {
                        ctx.rax = ERR_INVALID_ARGUMENT;
                        return;
                    }
                    let Ok(path) =
                        core::str::from_utf8(&request.path[..request.path_length as usize])
                    else {
                        ctx.rax = ERR_INVALID_ARGUMENT;
                        return;
                    };
                    let guarded = match operation {
                        crate::fs_service::FS_MKDIR_OPERATION => crate::ark::identity::OP_CREATE,
                        crate::fs_service::FS_DELETE_OPERATION => crate::ark::identity::OP_DELETE,
                        _ => crate::ark::identity::OP_READ,
                    };
                    if let Err(error) = guard_path(path, guarded) {
                        ctx.rax = error;
                        return;
                    }
                    ctx.rax = if operation == crate::fs_service::FS_MKDIR_OPERATION {
                        crate::fs_service::create_directory(path)
                            .map(|_| 0)
                            .unwrap_or(ERR_INVALID_ARGUMENT)
                    } else if operation == crate::fs_service::FS_DELETE_OPERATION {
                        crate::fs_service::delete(path)
                            .map(|_| 0)
                            .unwrap_or(ERR_PERMISSION)
                    } else if operation == crate::fs_service::FS_IS_DIRECTORY_OPERATION {
                        crate::fs_service::is_directory(path)
                            .map(|directory| directory as u64)
                            .unwrap_or(ERR_INVALID_ARGUMENT)
                    } else {
                        let Ok(output_bytes) = usize::try_from(request.output_bytes) else {
                            ctx.rax = ERR_INVALID_ARGUMENT;
                            return;
                        };
                        if output_bytes == 0 || output_bytes > MAX_LIST_BYTES {
                            ctx.rax = ERR_INVALID_ARGUMENT;
                            return;
                        }
                        let mut output = alloc::vec![0u8; output_bytes];
                        let listed = crate::fs_service::list(path, &mut output[..output_bytes]);
                        match listed {
                            Ok(0) => 0,
                            Ok(count) => {
                                let copied = crate::process::with_current_access(|_, space| {
                                    crate::memory::validate_user_range(
                                        space,
                                        request.output,
                                        count,
                                        crate::objects::UserAccess::Write,
                                    )
                                    .map_err(|_| ERR_BAD_ADDRESS)?;
                                    crate::memory::copy_to_user(
                                        space,
                                        request.output,
                                        &output[..count],
                                    )
                                    .map_err(|_| ERR_BAD_ADDRESS)
                                });
                                match copied {
                                    Some(Ok(())) => count as u64,
                                    Some(Err(error)) => error,
                                    None => ERR_PERMISSION,
                                }
                            }
                            Err(_) => ERR_INVALID_ARGUMENT,
                        }
                    };
                    return;
                }
                let (right, write) = match operation {
                    crate::fs_service::FS_READ_OPERATION
                        if ctx.rdx == crate::fs_service::FILE_READ_RIGHT =>
                    {
                        (crate::fs_service::FILE_READ_RIGHT, false)
                    }
                    crate::fs_service::FS_WRITE_OPERATION
                        if ctx.rdx == crate::fs_service::FILE_WRITE_RIGHT =>
                    {
                        (crate::fs_service::FILE_WRITE_RIGHT, true)
                    }
                    _ => {
                        ctx.rax = ERR_INVALID_ARGUMENT;
                        return;
                    }
                };
                if ctx.r8 as usize != core::mem::size_of::<crate::fs_service::FileIoRequest>() {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let mut descriptor_bytes =
                    [0u8; core::mem::size_of::<crate::fs_service::FileIoRequest>()];
                let grant = crate::process::with_current_access(|process, space| {
                    let grant = process
                        .capabilities
                        .authorize(crate::objects::AccessRequest {
                            token,
                            subject,
                            required_rights: crate::objects::Rights::from_bits(right),
                            expected_object_type: crate::objects::TYPE_ID_FILE_HANDLE,
                            context: process.pid,
                        })
                        .map_err(|_| ERR_PERMISSION)?;
                    crate::memory::copy_from_user(space, &mut descriptor_bytes, ctx.r10)
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                    Ok::<crate::objects::EmuruHandle, u64>(grant.object)
                });
                let handle = match grant {
                    Some(Ok(handle)) => handle,
                    Some(Err(error)) => {
                        ctx.rax = error;
                        return;
                    }
                    None => {
                        ctx.rax = ERR_PERMISSION;
                        return;
                    }
                };
                let descriptor = core::ptr::read_unaligned(
                    descriptor_bytes.as_ptr() as *const crate::fs_service::FileIoRequest
                );
                let Ok(length) = usize::try_from(descriptor.length) else {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                };
                if descriptor.version != 1
                    || descriptor.flags != 0
                    || descriptor.reserved != 0
                    || length == 0
                    || length > MAX_FILE_TRANSFER
                {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                if write {
                    if let Some(agent) = crate::process::current_agent() {
                        if !agent.charge_write(length as u64) {
                            ctx.rax = ERR_PERMISSION;
                            return;
                        }
                    }
                }
                let result = crate::process::with_current_access(|_, space| {
                    let mut data = [0u8; MAX_SYSCALL_BUFFER];
                    if write {
                        crate::memory::validate_user_range(
                            space,
                            descriptor.buffer,
                            length,
                            crate::objects::UserAccess::Read,
                        )
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                        let mut done = 0usize;
                        while done < length {
                            let chunk = core::cmp::min(MAX_SYSCALL_BUFFER, length - done);
                            crate::memory::copy_from_user(
                                space,
                                &mut data[..chunk],
                                descriptor.buffer + done as u64,
                            )
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                            let written = crate::fs_service::write(
                                handle,
                                descriptor.offset + done as u64,
                                &data[..chunk],
                            )
                            .map_err(|_| ERR_INVALID_ARGUMENT)?;
                            done += written;
                            if written < chunk {
                                break;
                            }
                        }
                        Ok(done)
                    } else {
                        crate::memory::validate_user_range(
                            space,
                            descriptor.buffer,
                            length,
                            crate::objects::UserAccess::Write,
                        )
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                        let mut done = 0usize;
                        while done < length {
                            let chunk = core::cmp::min(MAX_SYSCALL_BUFFER, length - done);
                            let count = crate::fs_service::read(
                                handle,
                                descriptor.offset + done as u64,
                                &mut data[..chunk],
                            )
                            .map_err(|_| ERR_INVALID_ARGUMENT)?;
                            if count == 0 {
                                break;
                            }
                            crate::memory::copy_to_user(
                                space,
                                descriptor.buffer + done as u64,
                                &data[..count],
                            )
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                            done += count;
                            if count < chunk {
                                break;
                            }
                        }
                        Ok(done)
                    }
                });
                ctx.rax = match result {
                    Some(Ok(count)) => count as u64,
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
            }
        }
        SYSCALL_SURFACE_CONTROL => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            if operation == crate::gpu::GPU_TELEMETRY_OPERATION {
                if ctx.rdx != crate::gpu::GPU_RIGHT_ADAPTER_QUERY
                    || ctx.r8 as usize != core::mem::size_of::<crate::gpu::GpuFrameTelemetry>()
                {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let checked = crate::process::with_current_access(|process, space| {
                    process
                        .capabilities
                        .authorize(crate::objects::AccessRequest {
                            token,
                            subject,
                            required_rights: crate::objects::Rights::from_bits(
                                crate::gpu::GPU_RIGHT_ADAPTER_QUERY,
                            ),
                            expected_object_type: crate::objects::TYPE_ID_GPU_ADAPTER,
                            context: process.pid,
                        })
                        .map_err(|_| ERR_PERMISSION)?;
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        core::mem::size_of::<crate::gpu::GpuFrameTelemetry>(),
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)
                });
                if !matches!(checked, Some(Ok(()))) {
                    ctx.rax = checked.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                    return;
                }
                let Some(telemetry) = crate::gpu::frame_telemetry() else {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                };
                let bytes = core::slice::from_raw_parts(
                    &telemetry as *const crate::gpu::GpuFrameTelemetry as *const u8,
                    core::mem::size_of::<crate::gpu::GpuFrameTelemetry>(),
                );
                ctx.rax = match crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, bytes).map_err(|_| ERR_BAD_ADDRESS)
                }) {
                    Some(Ok(())) => telemetry.completed_frames,
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
                return;
            }
            if operation == crate::gpu::SURFACE_CREATE_OPERATION {
                if ctx.rdx != crate::gpu::SURFACE_CREATE_RIGHTS
                    || ctx.r8 as usize != core::mem::size_of::<crate::gpu::SurfaceCreateRequest>()
                {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
                let mut bytes = [0u8; core::mem::size_of::<crate::gpu::SurfaceCreateRequest>()];
                let identity = crate::process::with_current_access(|process, space| {
                    let grant = process
                        .capabilities
                        .authorize(crate::objects::AccessRequest {
                            token,
                            subject,
                            required_rights: crate::objects::Rights::from_bits(
                                crate::gpu::SURFACE_CREATE_RIGHTS,
                            ),
                            expected_object_type: crate::objects::TYPE_ID_GPU_ADAPTER,
                            context: process.pid,
                        })
                        .map_err(|_| ERR_PERMISSION)?;
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        bytes.len(),
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                    crate::memory::copy_from_user(space, &mut bytes, ctx.r10)
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                    Ok::<_, u64>((
                        process.pid,
                        process.principal,
                        grant.granted_rights.contains(crate::objects::Rights::from_bits(
                            crate::gpu::GPU_RIGHT_MODESET,
                        )),
                        crate::objects::TypedHandle::<crate::objects::AddressSpaceObject>::from_raw_handle(
                            process.address_space,
                        ),
                    ))
                });
                let Some(Ok((pid, principal, can_manage_focus, address_space))) = identity else {
                    ctx.rax = identity.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                    return;
                };
                let Some(process) = crate::process::current_handle() else {
                    ctx.rax = ERR_PERMISSION;
                    return;
                };
                let mut request = core::ptr::read_unaligned(
                    bytes.as_ptr() as *const crate::gpu::SurfaceCreateRequest
                );
                let capability = match crate::gpu::create_surface(
                    process,
                    address_space,
                    principal,
                    pid,
                    can_manage_focus,
                    &mut request,
                ) {
                    Ok(capability) => capability,
                    Err(_) => {
                        ctx.rax = ERR_INVALID_ARGUMENT;
                        return;
                    }
                };
                core::ptr::write_unaligned(
                    bytes.as_mut_ptr() as *mut crate::gpu::SurfaceCreateRequest,
                    request,
                );
                let copied = crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, &bytes).map_err(|_| ERR_BAD_ADDRESS)
                });
                ctx.rax = match copied {
                    Some(Ok(())) => capability.raw(),
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
                if ctx.rax != capability.raw() {
                    let _ = crate::process::close_capability(process, capability);
                }
                return;
            }

            let (required_right, expected_size) = match operation {
                crate::gpu::SURFACE_ACQUIRE_OPERATION
                    if ctx.rdx == crate::gpu::SURFACE_RIGHT_ACQUIRE =>
                {
                    (
                        crate::gpu::SURFACE_RIGHT_ACQUIRE,
                        core::mem::size_of::<crate::gpu::SurfaceAcquireResponse>(),
                    )
                }
                crate::gpu::SURFACE_PRESENT_OPERATION
                    if ctx.rdx == crate::gpu::SURFACE_RIGHT_PRESENT =>
                {
                    (
                        crate::gpu::SURFACE_RIGHT_PRESENT,
                        core::mem::size_of::<crate::gpu::SurfacePresentRequest>(),
                    )
                }
                crate::gpu::SURFACE_RELEASE_OPERATION
                    if ctx.rdx == crate::gpu::SURFACE_RIGHT_ACQUIRE =>
                {
                    (
                        crate::gpu::SURFACE_RIGHT_ACQUIRE,
                        core::mem::size_of::<crate::gpu::SurfaceReleaseRequest>(),
                    )
                }
                crate::gpu::SURFACE_CONFIGURE_OPERATION
                    if ctx.rdx == crate::gpu::SURFACE_RIGHT_CONFIGURE =>
                {
                    (
                        crate::gpu::SURFACE_RIGHT_CONFIGURE,
                        core::mem::size_of::<crate::gpu::SurfaceConfigureRequest>(),
                    )
                }
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            if ctx.r8 as usize != expected_size {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let grant = crate::process::with_current_access(|process, space| {
                let grant = process
                    .capabilities
                    .authorize(crate::objects::AccessRequest {
                        token,
                        subject,
                        required_rights: crate::objects::Rights::from_bits(required_right),
                        expected_object_type: crate::objects::TYPE_ID_SURFACE,
                        context: process.pid,
                    })
                    .map_err(|_| ERR_PERMISSION)?;
                if operation == crate::gpu::SURFACE_ACQUIRE_OPERATION {
                    crate::memory::validate_user_range(
                        space,
                        ctx.r10,
                        expected_size,
                        crate::objects::UserAccess::Write,
                    )
                    .map_err(|_| ERR_BAD_ADDRESS)?;
                }
                Ok::<_, u64>((
                    grant.object,
                    process.pid,
                    grant
                        .granted_rights
                        .contains(crate::objects::Rights::from_bits(
                            crate::gpu::SURFACE_RIGHT_FOCUS_ADMIN,
                        )),
                ))
            });
            let Some(Ok((handle, pid, can_manage_focus))) = grant else {
                ctx.rax = grant.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                return;
            };
            if operation == crate::gpu::SURFACE_ACQUIRE_OPERATION {
                let response = match crate::gpu::acquire_surface_image(handle, pid) {
                    Ok(response) => response,
                    Err(_) => {
                        ctx.rax = ERR_WOULD_BLOCK;
                        return;
                    }
                };
                let bytes = core::slice::from_raw_parts(
                    &response as *const crate::gpu::SurfaceAcquireResponse as *const u8,
                    expected_size,
                );
                ctx.rax = match crate::process::with_current_access(|_, space| {
                    crate::memory::copy_to_user(space, ctx.r10, bytes).map_err(|_| ERR_BAD_ADDRESS)
                }) {
                    Some(Ok(())) => response.image_index as u64,
                    Some(Err(error)) => error,
                    None => ERR_PERMISSION,
                };
            } else {
                let mut bytes = [0u8; core::mem::size_of::<crate::gpu::SurfacePresentRequest>()];
                let copied = crate::process::with_current_access(|_, space| {
                    crate::memory::copy_from_user(space, &mut bytes[..expected_size], ctx.r10)
                        .map_err(|_| ERR_BAD_ADDRESS)
                });
                if !matches!(copied, Some(Ok(()))) {
                    ctx.rax = copied.and_then(Result::err).unwrap_or(ERR_PERMISSION);
                    return;
                }
                if operation == crate::gpu::SURFACE_CONFIGURE_OPERATION {
                    let request = core::ptr::read_unaligned(
                        bytes.as_ptr() as *const crate::gpu::SurfaceConfigureRequest
                    );
                    ctx.rax =
                        match crate::gpu::configure_surface(handle, pid, can_manage_focus, request)
                        {
                            Ok(epoch) => epoch,
                            Err(_) => ERR_INVALID_ARGUMENT,
                        };
                    return;
                }
                let result = if operation == crate::gpu::SURFACE_PRESENT_OPERATION {
                    let request = core::ptr::read_unaligned(
                        bytes.as_ptr() as *const crate::gpu::SurfacePresentRequest
                    );
                    crate::gpu::submit_surface(handle, pid, request)
                } else {
                    let request = core::ptr::read_unaligned(
                        bytes.as_ptr() as *const crate::gpu::SurfaceReleaseRequest
                    );
                    crate::gpu::release_surface_image(handle, pid, request)
                };
                ctx.rax = if result.is_ok() {
                    0
                } else {
                    ERR_INVALID_ARGUMENT
                };
            }
        }
        SYSCALL_CAPABILITY_CLOSE => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            if ctx.rsi != 1 || ctx.rdx != 0 || ctx.r10 != 0 || ctx.r8 != 0 {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(process_handle) = crate::process::current_handle() else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let subject_matches =
                crate::process::with_current_access(|process, _| process.principal == subject)
                    .unwrap_or(false);
            if !subject_matches {
                ctx.rax = ERR_PERMISSION;
                return;
            }
            ctx.rax = if crate::process::close_capability(process_handle, token).is_ok() {
                0
            } else {
                ERR_PERMISSION
            };
        }
        SYSCALL_RAYLEIGH => {
            // Only query and stats never touch the device.
            let touches =
                ctx.rdi != crate::rayleigh::OP_QUERY && ctx.rdi != crate::rayleigh::OP_STATS;
            if touches && crate::driver::virtio_gpu::rl_wait(ctx_ptr) {
                return;
            }
            ctx.rax = crate::rayleigh::syscall(ctx.rdi, ctx.r10, ctx.r8);
        }
        SYSCALL_TOPIC => crate::topic::syscall(ctx_ptr),
        SYSCALL_WINDOW => crate::wm::syscall(ctx_ptr),
        SYSCALL_MEMORY => {
            ctx.rax = crate::usr::memory_syscall(ctx.rdi, ctx.rsi);
        }
        SYSCALL_TIME => match ctx.rdi {
            0 => ctx.rax = crate::sleep::now_us(),
            1 => crate::sleep::block(ctx_ptr, None, ctx.rsi),
            2 => {
                ctx.rax = 0;
                let cpu = crate::scheduler::percpu::cpu_id();
                if crate::scheduler::has_runnable_peer(cpu) {
                    crate::scheduler::reschedule_from_interrupt(cpu, ctx_ptr);
                }
            }
            3 => ctx.rax = crate::platform::rtc::unix_seconds(),
            4 => ctx.rax = crate::scheduler::cycles_per_us(),
            _ => ctx.rax = ERR_INVALID_ARGUMENT,
        },
        SYSCALL_NETWORK => {
            let Some(token) = crate::objects::CapabilityToken::from_raw(ctx.rdi) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let Some(subject) = crate::objects::PrincipalId::new(ctx.r9) else {
                ctx.rax = ERR_PERMISSION;
                return;
            };
            let operation = ctx.rsi as u8;
            // Which object and right each operation needs. The stack
            // capability opens connections; a connection's own capability
            // is the only way to use it.
            let (object_type, right) = match operation {
                NET_INFO_OPERATION => (
                    crate::objects::TYPE_ID_NETWORK_STACK,
                    crate::net::NETWORK_RECV_RIGHT,
                ),
                NET_CONNECT_OPERATION => (
                    crate::objects::TYPE_ID_NETWORK_STACK,
                    crate::net::NETWORK_CONNECT_RIGHT,
                ),
                NET_SEND_OPERATION => (
                    crate::objects::TYPE_ID_TCP_CONNECTION,
                    crate::net::TCP_SEND_RIGHT,
                ),
                NET_LISTEN_OPERATION => (
                    crate::objects::TYPE_ID_NETWORK_STACK,
                    crate::net::NETWORK_LISTEN_RIGHT,
                ),
                NET_ACCEPT_OPERATION | NET_WAIT_ACCEPT_OPERATION => (
                    crate::objects::TYPE_ID_TCP_LISTENER,
                    crate::net::TCP_RECV_RIGHT,
                ),
                NET_RECV_OPERATION | NET_STATUS_OPERATION | NET_WAIT_OPERATION => (
                    crate::objects::TYPE_ID_TCP_CONNECTION,
                    crate::net::TCP_RECV_RIGHT,
                ),
                NET_CLOSE_OPERATION => (
                    crate::objects::TYPE_ID_TCP_CONNECTION,
                    crate::net::TCP_CLOSE_RIGHT,
                ),
                _ => {
                    ctx.rax = ERR_INVALID_ARGUMENT;
                    return;
                }
            };
            if ctx.rdx != right {
                ctx.rax = ERR_INVALID_ARGUMENT;
                return;
            }
            let length = (ctx.r8 as usize).min(MAX_SYSCALL_BUFFER);
            let map_err = |error: crate::net::NetError| match error {
                crate::net::NetError::WouldBlock | crate::net::NetError::ResolutionPending => {
                    ERR_WOULD_BLOCK
                }
                crate::net::NetError::Unavailable => ERR_NET_UNREACHABLE,
                crate::net::NetError::LinkFailure => ERR_BROKEN_PIPE,
                crate::net::NetError::NotBound => ERR_NOT_CONNECTED,
                _ => ERR_INVALID_ARGUMENT,
            };
            let result = crate::process::with_current_access(|process, space| {
                let grant = process
                    .capabilities
                    .authorize(crate::objects::AccessRequest {
                        token,
                        subject,
                        required_rights: crate::objects::Rights::from_bits(right),
                        expected_object_type: object_type,
                        context: process.pid,
                    })
                    .map_err(|_| ERR_PERMISSION)?;
                let id = grant.object.index();
                match operation {
                    NET_INFO_OPERATION => {
                        let info = crate::net::info();
                        let bytes = unsafe {
                            core::slice::from_raw_parts(
                                &info as *const _ as *const u8,
                                core::mem::size_of_val(&info),
                            )
                        };
                        let n = bytes.len().min(length);
                        crate::memory::copy_to_user(space, ctx.r10, &bytes[..n])
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                        Ok(n as u64)
                    }
                    NET_CONNECT_OPERATION => {
                        // Buffer: 4 address bytes, then the port (big-endian).
                        let mut target = [0u8; 6];
                        if length < 6 {
                            return Err(ERR_INVALID_ARGUMENT);
                        }
                        crate::memory::copy_from_user(space, &mut target, ctx.r10)
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                        let address = [target[0], target[1], target[2], target[3]];
                        let port = u16::from_be_bytes([target[4], target[5]]);
                        if unsafe {
                            process
                                .agent
                                .load(core::sync::atomic::Ordering::Acquire)
                                .as_ref()
                        }
                        .is_some_and(|agent| !agent.permits_connect(address, port))
                        {
                            return Err(ERR_PERMISSION);
                        }
                        // The new capability is issued after this closure
                        // (it needs the process arena); return the id.
                        crate::net::tcp_connect(address, port)
                            .map(|id| (1u64 << 63) | id as u64)
                            .map_err(map_err)
                    }
                    NET_LISTEN_OPERATION => {
                        let mut port = [0u8; 2];
                        if length < 2 {
                            return Err(ERR_INVALID_ARGUMENT);
                        }
                        crate::memory::copy_from_user(space, &mut port, ctx.r10)
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                        let port = u16::from_be_bytes(port);
                        if unsafe {
                            process
                                .agent
                                .load(core::sync::atomic::Ordering::Acquire)
                                .as_ref()
                        }
                        .is_some_and(|agent| !agent.permits_listen(port))
                        {
                            return Err(ERR_PERMISSION);
                        }
                        crate::net::tcp_listen(port)
                            .map(|id| id as u64)
                            .map_err(map_err)
                    }
                    NET_ACCEPT_OPERATION => crate::net::tcp_accept(id)
                        .map(|id| id as u64)
                        .map_err(map_err),
                    NET_WAIT_OPERATION | NET_WAIT_ACCEPT_OPERATION => Ok(id as u64),
                    NET_SEND_OPERATION => {
                        let mut bytes = alloc::vec![0u8; length];
                        crate::memory::copy_from_user(space, &mut bytes, ctx.r10)
                            .map_err(|_| ERR_BAD_ADDRESS)?;
                        crate::net::tcp_send(id, &bytes)
                            .map(|n| n as u64)
                            .map_err(map_err)
                    }
                    NET_RECV_OPERATION => {
                        crate::memory::validate_user_range(
                            space,
                            ctx.r10,
                            length,
                            crate::objects::UserAccess::Write,
                        )
                        .map_err(|_| ERR_BAD_ADDRESS)?;
                        let mut bytes = alloc::vec![0u8; length];
                        let n = crate::net::tcp_recv(id, &mut bytes).map_err(map_err)?;
                        if n > 0 {
                            crate::memory::copy_to_user(space, ctx.r10, &bytes[..n])
                                .map_err(|_| ERR_BAD_ADDRESS)?;
                        }
                        Ok(n as u64)
                    }
                    NET_STATUS_OPERATION => {
                        crate::net::tcp_state(id).map(|s| s as u64).map_err(map_err)
                    }
                    _ => {
                        crate::net::tcp_close(id);
                        Ok(0)
                    }
                }
            });
            ctx.rax = match result {
                // Parked outside the closure: it holds pins on this process.
                Some(Ok(id))
                    if operation == NET_WAIT_OPERATION
                        || operation == NET_WAIT_ACCEPT_OPERATION =>
                {
                    crate::net::wait(ctx_ptr, id as u32, ctx.r8);
                    return;
                }
                Some(Ok(value))
                    if matches!(
                        operation,
                        NET_CONNECT_OPERATION | NET_LISTEN_OPERATION | NET_ACCEPT_OPERATION
                    ) =>
                {
                    let id = (value & 0xffff_ffff) as u32;
                    let issued = crate::process::current_handle().and_then(|process| {
                        let authority = crate::net::tcp_authority(id)?;
                        unsafe {
                            crate::process::issue_object_capability(
                                process,
                                crate::objects::Rights::from_bits(
                                    if operation == NET_LISTEN_OPERATION {
                                        crate::net::TCP_RECV_RIGHT
                                    } else {
                                        crate::net::TCP_RIGHTS
                                    },
                                ),
                                authority,
                            )
                        }
                        .ok()
                    });
                    match issued {
                        Some(capability) => capability.raw(),
                        None => {
                            crate::net::tcp_close(id);
                            crate::net::tcp_unlisten(id);
                            ERR_PERMISSION
                        }
                    }
                }
                Some(Ok(value)) => value,
                Some(Err(error)) => error,
                None => ERR_PERMISSION,
            };
        }
        SYSCALL_SYSTEM => {
            ctx.rax = crate::sysinfo::syscall(ctx.rdi, ctx.rsi, ctx.r10, ctx.r8);
        }
        _ => ctx.rax = ERR_UNKNOWN_SYSCALL,
    }
}

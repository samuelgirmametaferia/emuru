// interrupts/mod.rs
pub mod apic;
pub mod gdt;
pub mod idt;
pub mod ioapic;
pub mod pic;
pub mod syscall;

use crate::panic::run_fallback_console;
use core::arch::global_asm;
use core::sync::atomic::{AtomicU64, Ordering};

static mut GLOBAL_CONSOLE: *mut fb_console::FallbackConsole = core::ptr::null_mut();
static SYSTEM_TICKS: AtomicU64 = AtomicU64::new(0);

pub fn register_console(console: &mut fb_console::FallbackConsole) {
    unsafe {
        GLOBAL_CONSOLE = console as *mut _;
    }
}

pub fn get_system_ticks() -> u64 {
    SYSTEM_TICKS.load(Ordering::Acquire)
}

pub fn write_console(message: &str) {
    crate::serial_print!("{}", message);
    unsafe {
        if !GLOBAL_CONSOLE.is_null() {
            (*GLOBAL_CONSOLE).log_kernel_output(message, fb_console::engine::ConsoleColor::WHITE);
            (*GLOBAL_CONSOLE).update_display();
        }
    }
}

global_asm!(
    r#"
.macro ISR_NO_ERR_CODE vector
.global isr\vector
isr\vector:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    push 0 // dummy error code
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov rcx, rsp
    mov rdx, \vector
    sub rsp, 32
    call common_exception_handler
    // should not reach here
    add rsp, 32
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    add rsp, 8
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq
.endm

.macro ISR_ERR_CODE vector
.global isr\vector
isr\vector:
    test byte ptr [rsp + 16], 3
    jz 8f
    swapgs
8:
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov rcx, rsp
    mov rdx, \vector
    sub rsp, 32
    call common_exception_handler
    // should not reach here
    add rsp, 32
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    add rsp, 8
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq
.endm

ISR_NO_ERR_CODE 0  // #DE Division by Zero
ISR_NO_ERR_CODE 1  // #DB Debug
ISR_NO_ERR_CODE 3  // #BP Breakpoint
ISR_NO_ERR_CODE 4  // #OF Overflow
ISR_NO_ERR_CODE 5  // #BR Bound Range Exceeded
ISR_NO_ERR_CODE 6  // #UD Invalid Opcode
ISR_NO_ERR_CODE 7  // #NM Device Not Available
ISR_ERR_CODE    8  // #DF Double Fault
ISR_ERR_CODE    10 // #TS Invalid TSS
ISR_ERR_CODE    11 // #NP Segment Not Present
ISR_ERR_CODE    12 // #SS Stack-Segment Fault
ISR_ERR_CODE    13 // #GP General Protection Fault
ISR_ERR_CODE    14 // #PF Page Fault
ISR_NO_ERR_CODE 16 // #MF x87 Floating-Point Exception
ISR_ERR_CODE    17 // #AC Alignment Check
ISR_NO_ERR_CODE 18 // #MC Machine Check
ISR_NO_ERR_CODE 19 // #XM SIMD Floating-Point Exception
ISR_NO_ERR_CODE 20 // #VE Virtualization Exception

.macro IRQ_FULL_CONTEXT name handler
.global \name
\name:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    // Build a complete CpuContext independently of the hardware frame. For a
    // ring-0 interrupt the CPU omits RSP/SS; synthesize them explicitly.
    sub rsp, 168
    mov [rsp + 0], r15;  mov [rsp + 8], r14;  mov [rsp + 16], r13;
    mov [rsp + 24], r12; mov [rsp + 32], r11; mov [rsp + 40], r10;
    mov [rsp + 48], r9;  mov [rsp + 56], r8;  mov [rsp + 64], rbp;
    mov [rsp + 72], rdi; mov [rsp + 80], rsi; mov [rsp + 88], rdx;
    mov [rsp + 96], rcx; mov [rsp + 104], rbx; mov [rsp + 112], rax;
    mov qword ptr [rsp + 120], 0
    lea r11, [rsp + 168]
    mov rax, [r11 + 0];  mov [rsp + 128], rax
    mov rax, [r11 + 8];  mov [rsp + 136], rax
    mov rax, [r11 + 16]; mov [rsp + 144], rax
    test byte ptr [rsp + 136], 3
    jnz 1f
    lea rax, [r11 + 24]
    mov [rsp + 152], rax
    xor eax, eax
    mov ax, ss
    mov [rsp + 160], rax
    jmp 2f
1:
    mov rax, [r11 + 24]; mov [rsp + 152], rax
    mov rax, [r11 + 32]; mov [rsp + 160], rax
2:
    mov r12, rsp
    and rsp, -16
    mov rcx, r12
    sub rsp, 32
    call \handler
    mov rsp, r12

    // Construct a fresh IRET frame on the selected target stack. This changes
    // kernel stacks correctly as well as returning across ring boundaries.
    mov rdx, rsp
    test byte ptr [rdx + 136], 3
    jnz 3f
    mov rcx, [rdx + 152]
    sub rcx, 24
    mov rax, [rdx + 128]; mov [rcx + 0], rax
    mov rax, [rdx + 136]; mov [rcx + 8], rax
    mov rax, [rdx + 144]; mov [rcx + 16], rax
    jmp 4f
3:
    lea rcx, [rdx + 168]
    mov rax, [rdx + 128]; mov [rcx + 0], rax
    mov rax, [rdx + 136]; mov [rcx + 8], rax
    mov rax, [rdx + 144]; mov [rcx + 16], rax
    mov rax, [rdx + 152]; mov [rcx + 24], rax
    mov rax, [rdx + 160]; mov [rcx + 32], rax
4:
    mov [rdx + 120], rcx
    mov r15, [rdx + 0];  mov r14, [rdx + 8];  mov r13, [rdx + 16];
    mov r12, [rdx + 24]; mov r11, [rdx + 32]; mov r10, [rdx + 40];
    mov r9, [rdx + 48];  mov r8, [rdx + 56];  mov rbp, [rdx + 64];
    mov rdi, [rdx + 72]; mov rsi, [rdx + 80]; mov rcx, [rdx + 96];
    mov rbx, [rdx + 104]; mov rax, [rdx + 112]
    test byte ptr [rdx + 136], 3
    jz 9f
    swapgs
9:
    mov rsp, [rdx + 120]
    mov rdx, [rdx + 88]
    iretq
.endm

IRQ_FULL_CONTEXT isr32_timer timer_handler_rust

.global isr33_keyboard
isr33_keyboard:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    
    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    call keyboard_handler_rust
    mov rsp, rbp

    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq

IRQ_FULL_CONTEXT isr128_resched resched_handler_rust

// Deferred kernel work needs a doorbell, not a scheduling interrupt. This
// minimal handler preserves the interrupted executor context and only EOIs.
.global isr129_async_wake
isr129_async_wake:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    call async_wake_handler_rust
    mov rsp, rbp
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq

// TLB shootdowns preserve the interrupted context and acknowledge only after
// the requested invalidation has architecturally completed.
.global isr130_tlb_shootdown
isr130_tlb_shootdown:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    call tlb_shootdown_handler_rust
    mov rsp, rbp
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq

// Device IRQs deliberately use a small non-scheduling frame. The handler does
// only a lock-free counter update and LAPIC EOI; WASM execution happens later
// in task context when the driver polls its interrupt capability.
.macro DRIVER_IRQ vector
.global driver_irq_\vector
driver_irq_\vector:
    test byte ptr [rsp + 8], 3
    jz 8f
    swapgs
8:
    push rax; push rbx; push rcx; push rdx; push rsi; push rdi; push rbp;
    push r8; push r9; push r10; push r11; push r12; push r13; push r14; push r15;
    mov rbp, rsp
    and rsp, -16
    mov ecx, \vector
    sub rsp, 32
    call driver_irq_handler_rust
    mov rsp, rbp
    pop r15; pop r14; pop r13; pop r12; pop r11; pop r10; pop r9; pop r8;
    pop rbp; pop rdi; pop rsi; pop rdx; pop rcx; pop rbx; pop rax;
    test byte ptr [rsp + 8], 3
    jz 9f
    swapgs
9:
    iretq
.endm

.irp vector,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,127
DRIVER_IRQ \vector
.endr

.align 8
.global driver_irq_stub_table
driver_irq_stub_table:
.irp vector,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,127
.quad driver_irq_\vector
.endr
"#
);

extern "C" {
    fn isr0();
    fn isr1();
    fn isr3();
    fn isr4();
    fn isr5();
    fn isr6();
    fn isr7();
    fn isr8();
    fn isr10();
    fn isr11();
    fn isr12();
    fn isr13();
    fn isr14();
    fn isr16();
    fn isr17();
    fn isr18();
    fn isr19();
    fn isr20();

    fn isr32_timer();
    fn isr33_keyboard();
    fn isr128_resched();
    fn isr129_async_wake();
    fn isr130_tlb_shootdown();
    static driver_irq_stub_table: [u64; 80];
}

#[repr(C)]
pub struct CpuRegisters {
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
}

#[repr(C)]
pub struct ExceptionContext {
    pub registers: CpuRegisters,
    pub error_code: u64,
    pub rip: u64,
    pub cs: u64,
    pub rflags: u64,
    pub rsp: u64,
    pub ss: u64,
}

struct StackWriter {
    buf: [u8; 1024],
    len: usize,
}

impl StackWriter {
    fn new() -> Self {
        Self {
            buf: [0; 1024],
            len: 0,
        }
    }

    fn as_str(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }
}

impl core::fmt::Write for StackWriter {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let bytes = s.as_bytes();
        let limit = self.buf.len() - self.len;
        let to_copy = core::cmp::min(bytes.len(), limit);
        self.buf[self.len..self.len + to_copy].copy_from_slice(&bytes[..to_copy]);
        self.len += to_copy;
        Ok(())
    }
}

#[no_mangle]
pub unsafe extern "win64" fn common_exception_handler(context: *mut ExceptionContext, vector: u64) {
    use core::fmt::Write;

    if vector == 8 || vector == 13 || vector == 14 {
        core::arch::asm!("cli", options(nomem, nostack, preserves_flags));
    }

    let exception_name = match vector {
        0 => "Divide-by-Zero (#DE)",
        1 => "Debug Exception (#DB)",
        3 => "Breakpoint (#BP)",
        4 => "Overflow (#OF)",
        5 => "Bound Range Exceeded (#BR)",
        6 => "Invalid Opcode (#UD)",
        7 => "Device Not Available (#NM)",
        8 => "Double Fault (#DF)",
        10 => "Invalid TSS (#TS)",
        11 => "Segment Not Present (#NP)",
        12 => "Stack-Segment Fault (#SS)",
        13 => "General Protection Fault (#GP)",
        14 => "Page Fault (#PF)",
        16 => "x87 Floating-Point Exception (#MF)",
        17 => "Alignment Check (#AC)",
        18 => "Machine Check (#MC)",
        19 => "SIMD Floating-Point Exception (#XM)",
        20 => "Virtualization Exception (#VE)",
        _ => "Unknown Exception",
    };

    // Faults originating at ring 3 terminate only the current process.  The
    // interrupt frame is redirected to the synchronous kernel recovery point;
    // kernel-originated exceptions still follow the fatal diagnostic path.
    if (*context).cs & 3 == 3 {
        let error_code = (*context).error_code;
        crate::process::mark_faulted(vector as u8, error_code);
        crate::serial_log!(
            "contained user fault: vector={} error={:#x} rip={:#x}",
            vector,
            error_code,
            (*context).rip
        );
        let cpu_id = crate::scheduler::percpu::cpu_id();
        if crate::scheduler::current_task_is_process_thread(cpu_id) {
            crate::scheduler::terminate_current_from_context(
                cpu_id,
                context as *mut crate::objects::CpuContext,
            );
        } else {
            crate::interrupts::syscall::return_current_user_to_kernel(
                &mut *(context as *mut crate::objects::CpuContext),
                0x8000_0000_0000_0000 | (vector << 48) | (error_code & 0x0000_ffff_ffff_ffff),
            );
        }
        return;
    }

    let mut msg_writer = StackWriter::new();
    let _ = core::write!(
        msg_writer,
        "Exception: {} [Vector {}, Error Code: 0x{:016X}]\n",
        exception_name,
        vector,
        (*context).error_code
    );

    let mut ext_writer = StackWriter::new();

    if vector == 14 {
        let mut cr2: u64;
        core::arch::asm!("mov {}, cr2", out(reg) cr2, options(nomem, nostack, preserves_flags));
        let _ = core::write!(ext_writer, "Fault Address (CR2): 0x{:016X}\n", cr2);
    }

    let _ = core::write!(
        ext_writer,
        "Instruction Pointer (RIP): 0x{:016X}\nStack Pointer (RSP):     0x{:016X}\n\n\
        Registers:\n\
        \x20 RAX: 0x{:016X}  RBX: 0x{:016X}  RCX: 0x{:016X}\n\
        \x20 RDX: 0x{:016X}  RSI: 0x{:016X}  RDI: 0x{:016X}\n\
        \x20 RBP: 0x{:016X}  R8:  0x{:016X}  R9:  0x{:016X}\n\
        \x20 R10: 0x{:016X}  R11: 0x{:016X}  R12: 0x{:016X}\n\
        \x20 R13: 0x{:016X}  R14: 0x{:016X}  R15: 0x{:016X}\n\
        \x20 CS:  0x{:04X}  SS:  0x{:04X}  RFLAGS: 0x{:016X}\n",
        (*context).rip,
        (*context).rsp,
        (*context).registers.rax,
        (*context).registers.rbx,
        (*context).registers.rcx,
        (*context).registers.rdx,
        (*context).registers.rsi,
        (*context).registers.rdi,
        (*context).registers.rbp,
        (*context).registers.r8,
        (*context).registers.r9,
        (*context).registers.r10,
        (*context).registers.r11,
        (*context).registers.r12,
        (*context).registers.r13,
        (*context).registers.r14,
        (*context).registers.r15,
        (*context).cs,
        (*context).ss,
        (*context).rflags
    );

    {
        let _ = crate::panic::serial_write_bytes(b"\n!!! UNHANDLED EXCEPTION (serial) !!!\n");
        let _ = crate::panic::serial_write_bytes(msg_writer.as_str().as_bytes());
        let _ = crate::panic::serial_write_bytes(ext_writer.as_str().as_bytes());
    }

    run_fallback_console(
        "\n!!! UNHANDLED EXCEPTION !!!\n",
        msg_writer.as_str(),
        Some(ext_writer.as_str()),
    );
}

pub fn init(hhdm_offset: u64, acpi_rsdp: u64) {
    unsafe {
        let transition_stack = gdt::init_cpu(0);
        let bsp_apic = ((core::arch::x86_64::__cpuid(1).ebx >> 24) & 0xff) as u64;
        crate::scheduler::smp::init_cpu_local_for(0, bsp_apic, transition_stack);
    }

    unsafe {
        idt::set_vector(0, isr0 as *const () as u64, 0);
        idt::set_vector(1, isr1 as *const () as u64, 0);
        idt::set_vector(3, isr3 as *const () as u64, 0);
        idt::set_vector(4, isr4 as *const () as u64, 0);
        idt::set_vector(5, isr5 as *const () as u64, 0);
        idt::set_vector(6, isr6 as *const () as u64, 0);
        idt::set_vector(7, isr7 as *const () as u64, 0);
        idt::set_vector(8, isr8 as *const () as u64, 1);
        idt::set_vector(10, isr10 as *const () as u64, 0);
        idt::set_vector(11, isr11 as *const () as u64, 0);
        idt::set_vector(12, isr12 as *const () as u64, 0);
        idt::set_vector(13, isr13 as *const () as u64, 2);
        idt::set_vector(14, isr14 as *const () as u64, 3);
        idt::set_vector(16, isr16 as *const () as u64, 0);
        idt::set_vector(17, isr17 as *const () as u64, 0);
        idt::set_vector(18, isr18 as *const () as u64, 0);
        idt::set_vector(19, isr19 as *const () as u64, 0);
        idt::set_vector(20, isr20 as *const () as u64, 0);

        idt::set_vector(32, isr32_timer as *const () as u64, 0);
        idt::set_vector(33, isr33_keyboard as *const () as u64, 0);
        for (index, handler) in driver_irq_stub_table.iter().enumerate() {
            idt::set_vector(48 + index, *handler, 0);
        }
        idt::set_vector(128, isr128_resched as *const () as u64, 0);
        idt::set_vector(129, isr129_async_wake as *const () as u64, 0);
        idt::set_vector(130, isr130_tlb_shootdown as *const () as u64, 0);
    }

    idt::init();

    pic::init();
    if !unsafe { crate::input::init_hardware() } {
        crate::serial_log!("keyboard: i8042 initialization timed out");
    }

    unsafe {
        apic::init(hhdm_offset);

        let bsp_apic = ((core::arch::x86_64::__cpuid(1).ebx >> 24) & 0xff) as u8;
        if let Some(route) = crate::platform::acpi::legacy_irq_route(acpi_rsdp, hhdm_offset, 1) {
            if ioapic::route(route, 33, bsp_apic) {
                pic::mask_keyboard();
                crate::serial_log!("keyboard: MADT I/O APIC route gsi={} vector=33", route.gsi);
            }
        }

        syscall::syscall_init();
    }

    unsafe {
        core::arch::asm!("sti", options(nomem, nostack));
    }
}

#[no_mangle]
pub unsafe extern "C" fn timer_handler_rust(ctx_ptr: *mut crate::objects::CpuContext) {
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter, crate::trace::Event::InterruptExit, 32,
    );
    let tick = SYSTEM_TICKS.fetch_add(1, Ordering::AcqRel).wrapping_add(1);
    apic::lapic_eoi();

    if !crate::scheduler::preemption_enabled() {
        return;
    }
    let cpu_id = crate::scheduler::percpu::cpu_id();
    let budget_expired = crate::scheduler::tick(cpu_id, 1);
    // An AP with no scheduled thread is executing the kernel async worker
    // loop. Its timer may account and replenish budgets, but must not rewrite
    // that executor context into the thread scheduler's idle context. A real
    // thread dispatch to such a CPU arrives through the explicit reschedule
    // IPI instead.
    if crate::scheduler::percpu::current_task(cpu_id).is_none() {
        return;
    }
    // A modest fixed quantum until the local APIC timer becomes deadline-mode.
    // Budget exhaustion preempts immediately; ordinary fairness rotates every
    // fifth timer interrupt.
    if budget_expired || (tick % 5 == 0 && crate::scheduler::has_runnable_peer(cpu_id)) {
        crate::scheduler::reschedule_from_interrupt(cpu_id, ctx_ptr);
    }
}

#[no_mangle]
pub unsafe extern "C" fn async_wake_handler_rust() {
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter, crate::trace::Event::InterruptExit, 129,
    );
    apic::lapic_eoi();
}

#[no_mangle]
pub unsafe extern "C" fn tlb_shootdown_handler_rust() {
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter,
        crate::trace::Event::InterruptExit,
        130,
    );
    crate::scheduler::pcid::handle_shootdown();
    apic::lapic_eoi();
}

#[no_mangle]
pub unsafe extern "C" fn keyboard_handler_rust() {
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter, crate::trace::Event::InterruptExit, 33,
    );
    let scancode: u8;
    core::arch::asm!("in al, 0x60", out("al") scancode, options(nomem, nostack));

    crate::trace::keyboard_irq(scancode);

    crate::input::handle_scancode(scancode);

    if !GLOBAL_CONSOLE.is_null() {
        (*GLOBAL_CONSOLE).process_scancode(scancode);
    }

    // ExtINT delivery traverses both interrupt controllers. Acknowledge the
    // source PIC first, then release the LAPIC in-service entry; omitting the
    // latter wedges the keyboard route after its first interrupt.
    core::arch::asm!("out 0x20, al", in("al") 0x20u8, options(nomem, nostack));
    apic::lapic_eoi();
}

#[no_mangle]
pub unsafe extern "C" fn driver_irq_handler_rust(vector: u64) {
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::InterruptEnter, crate::trace::Event::InterruptExit, vector,
    );
    if vector < 256 {
        crate::driver::irq::signal(vector as u8);
    }
    apic::lapic_eoi();
}

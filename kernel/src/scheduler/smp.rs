// src/scheduler/smp.rs

use crate::interrupts::apic::apic_enable_local;
use crate::scheduler::executor::{read_tsc, run_worker};
use alloc::boxed::Box;
use core::arch::asm;
use core::ptr;
use core::sync::atomic::{fence, AtomicPtr, AtomicUsize, Ordering};

#[cfg(feature = "boot-verbose")]
macro_rules! smp_debug { ($($argument:tt)*) => { crate::serial_log!($($argument)*); } }
#[cfg(not(feature = "boot-verbose"))]
macro_rules! smp_debug {
    ($($argument:tt)*) => {{
        if false { crate::serial_log!($($argument)*); }
    }}
}

#[repr(C)]
pub struct CpuLocal {
    pub scratch_user_rsp: u64,  // Offset 0: used by syscall_entry
    pub kernel_stack_top: u64,  // Offset 8: used by syscall_entry
    pub apic_id: u64,           // Offset 16: core APIC ID
    pub user_recovery_rsp: u64, // Offset 24: synchronous ring-3 recovery stack
    pub user_exit_code: u64,    // Offset 32: syscall exit or contained fault code
    pub logical_id: u64,        // Offset 40: read by percpu::cpu_id
}

/// Set once CPU 0's GS base names its `CpuLocal`. Application processors bind
/// theirs before running any other Rust code, so from then on `gs:[40]` is
/// valid in every kernel context.
pub static GS_READY: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);

/// What an application processor's GS names until its own block is allocated.
static mut EARLY_LOCALS: [CpuLocal; crate::scheduler::percpu::MAX_CPUS] = [const {
    CpuLocal {
        scratch_user_rsp: 0,
        kernel_stack_top: 0,
        apic_id: 0,
        user_recovery_rsp: 0,
        user_exit_code: 0,
        logical_id: 0,
    }
};
    crate::scheduler::percpu::MAX_CPUS];

static CPU_LOCAL_PTRS: [AtomicPtr<CpuLocal>; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicPtr::new(ptr::null_mut()) }; crate::scheduler::percpu::MAX_CPUS];

/// Tracks total active CPU cores in the system (BSP + APs).
pub static ACTIVE_CORES: AtomicUsize = AtomicUsize::new(1);

static AP_ACK_COUNT: AtomicUsize = AtomicUsize::new(0);

/// Initializes CPU-local storage and configures GS bases for safe per-core operation.
pub unsafe fn init_cpu_local_for(
    logical_id: usize,
    apic_id: u64,
    kernel_stack_top: u64,
) -> &'static mut CpuLocal {
    let cpu_local = Box::leak(Box::new(CpuLocal {
        scratch_user_rsp: 0,
        kernel_stack_top,
        apic_id,
        user_recovery_rsp: 0,
        user_exit_code: 0,
        logical_id: logical_id as u64,
    }));
    bind_gs(cpu_local);

    if let Some(slot) = CPU_LOCAL_PTRS.get(logical_id) {
        slot.store(cpu_local as *mut _, Ordering::Release);
    }
    GS_READY.store(true, Ordering::Release);

    cpu_local
}

unsafe fn bind_gs(cpu_local: *const CpuLocal) {
    let ptr = cpu_local as u64;
    let low = ptr as u32;
    let high = (ptr >> 32) as u32;

    // Set IA32_GS_BASE (0xC0000101) for kernel mode GS-relative accesses
    asm!(
        "wrmsr",
        in("ecx") 0xC0000101u32,
        in("eax") low,
        in("edx") high,
        options(nostack, preserves_flags)
    );

    // Userspace starts with a null GS base. `swapgs` moves this CpuLocal pointer
    // into IA32_KERNEL_GS_BASE immediately before IRET to ring 3.
    asm!(
        "wrmsr",
        in("ecx") 0xC0000102u32,
        in("eax") 0u32,
        in("edx") 0u32,
        options(nostack, preserves_flags)
    );
}

pub unsafe fn init_cpu_local(apic_id: u64, kernel_stack_top: u64) -> &'static mut CpuLocal {
    init_cpu_local_for(apic_id as usize, apic_id, kernel_stack_top)
}

pub fn set_user_exit_code(cpu_id: usize, code: u64) {
    let Some(slot) = CPU_LOCAL_PTRS.get(cpu_id) else {
        return;
    };
    let ptr = slot.load(Ordering::Acquire);
    if !ptr.is_null() {
        unsafe {
            (*ptr).user_exit_code = code;
        }
    }
}

unsafe fn force_page_writable(hhdm_offset: u64, phys_addr: u64) {
    let mut cr3: u64;
    asm!(
        "mov {}, cr3",
        out(reg) cr3,
        options(nomem, nostack, preserves_flags)
    );

    let virt = hhdm_offset + phys_addr;

    let pml4_idx = ((virt >> 39) & 0x1FF) as usize;
    let pdpt_idx = ((virt >> 30) & 0x1FF) as usize;
    let pd_idx = ((virt >> 21) & 0x1FF) as usize;
    let pt_idx = ((virt >> 12) & 0x1FF) as usize;

    let pml4 = (hhdm_offset + (cr3 & !0xFFF)) as *mut u64;
    let pml4e = core::ptr::read_volatile(pml4.add(pml4_idx));
    assert!(
        pml4e & 1 != 0,
        "force_page_writable: PML4 entry not present"
    );

    let pdpt = (hhdm_offset + (pml4e & !0xFFF)) as *mut u64;
    let pdpte = core::ptr::read_volatile(pdpt.add(pdpt_idx));
    assert!(
        pdpte & 1 != 0,
        "force_page_writable: PDPT entry not present"
    );
    assert!(
        pdpte & (1 << 7) == 0,
        "force_page_writable: unexpected 1GB page"
    );

    let pd = (hhdm_offset + (pdpte & !0xFFF)) as *mut u64;
    let pde = core::ptr::read_volatile(pd.add(pd_idx));
    assert!(pde & 1 != 0, "force_page_writable: PD entry not present");

    if pde & (1 << 7) != 0 {
        let new_pde = pde | (1 << 1);
        core::ptr::write_volatile(pd.add(pd_idx), new_pde);
        asm!("invlpg [{0}]", in(reg) virt, options(nostack, preserves_flags));
        return;
    }

    let pt = (hhdm_offset + (pde & !0xFFF)) as *mut u64;
    let pte = core::ptr::read_volatile(pt.add(pt_idx));
    assert!(pte & 1 != 0, "force_page_writable: PT entry not present");

    let new_pte = (pte | (1 << 1)) & !(1u64 << 63);
    core::ptr::write_volatile(pt.add(pt_idx), new_pte);

    asm!("invlpg [{0}]", in(reg) virt, options(nostack, preserves_flags));
}

unsafe fn force_page_executable(hhdm_offset: u64, phys_addr: u64) -> bool {
    let mut cr3: u64;
    asm!(
        "mov {}, cr3",
        out(reg) cr3,
        options(nomem, nostack, preserves_flags)
    );

    let virt = hhdm_offset + phys_addr;
    let pml4_idx = ((virt >> 39) & 0x1FF) as usize;
    let pdpt_idx = ((virt >> 30) & 0x1FF) as usize;
    let pd_idx = ((virt >> 21) & 0x1FF) as usize;
    let pt_idx = ((virt >> 12) & 0x1FF) as usize;

    let pml4 = (hhdm_offset + (cr3 & !0xFFF)) as *mut u64;
    let pml4e = core::ptr::read_volatile(pml4.add(pml4_idx));
    if pml4e & 1 == 0 {
        smp_debug!(
            "force_page_executable: PML4 entry not present for {:#x}",
            phys_addr
        );
        return false;
    }

    let pdpt = (hhdm_offset + (pml4e & !0xFFF)) as *mut u64;
    let pdpte = core::ptr::read_volatile(pdpt.add(pdpt_idx));
    if pdpte & 1 == 0 {
        smp_debug!(
            "force_page_executable: PDPT entry not present for {:#x}",
            phys_addr
        );
        return false;
    }
    if pdpte & (1 << 7) != 0 {
        smp_debug!(
            "force_page_executable: 1GB page at PDPT for {:#x}, cannot clear NX",
            phys_addr
        );
        return false;
    }

    let pd = (hhdm_offset + (pdpte & !0xFFF)) as *mut u64;
    let pde = core::ptr::read_volatile(pd.add(pd_idx));
    if pde & 1 == 0 {
        smp_debug!(
            "force_page_executable: PD entry not present for {:#x}",
            phys_addr
        );
        return false;
    }
    if pde & (1 << 7) != 0 {
        // 2MB huge page - clear NX at PD level
        let new_pde = pde & !(1u64 << 63);
        core::ptr::write_volatile(pd.add(pd_idx), new_pde);
        asm!("invlpg [{0}]", in(reg) virt, options(nostack, preserves_flags));
        smp_debug!(
            "force_page_executable: cleared NX on 2MB huge page at {:#x}",
            phys_addr
        );
        return true;
    }

    let pt = (hhdm_offset + (pde & !0xFFF)) as *mut u64;
    let pte = core::ptr::read_volatile(pt.add(pt_idx));
    if pte & 1 == 0 {
        smp_debug!(
            "force_page_executable: PT entry not present for {:#x}",
            phys_addr
        );
        return false;
    }

    let new_pte = pte & !(1u64 << 63);
    core::ptr::write_volatile(pt.add(pt_idx), new_pte);
    asm!("invlpg [{0}]", in(reg) virt, options(nostack, preserves_flags));
    smp_debug!(
        "force_page_executable: cleared NX on 4KB page at {:#x}",
        phys_addr
    );
    true
}

fn detect_logical_cpu_count() -> usize {
    let cpuid = unsafe { core::arch::x86_64::__cpuid(1) };
    let count = ((cpuid.ebx >> 16) & 0xFF) as usize;
    if count == 0 {
        1
    } else {
        count
    }
}

fn get_bsp_apic_id() -> u8 {
    let cpuid = unsafe { core::arch::x86_64::__cpuid(1) };
    let apic_id = ((cpuid.ebx >> 24) & 0xFF) as u8;
    smp_debug!("get_bsp_apic_id: CPUID reports APIC ID = {}", apic_id);
    apic_id
}

/// Busy-wait until TSC reaches `deadline`.
#[inline(always)]
fn spin_until_tsc(deadline: u64) {
    while read_tsc() < deadline {
        core::hint::spin_loop();
    }
}

/// Approximate delay using TSC (~2 GHz assumed minimum).
#[inline(always)]
fn tsc_delay_ms(ms: u64) {
    const CYCLES_PER_MS: u64 = 2_000_000;
    let deadline = read_tsc().wrapping_add(ms * CYCLES_PER_MS);
    spin_until_tsc(deadline);
}

/// Wait for AP_ACK with a TSC-based timeout. Returns true if AP signalled ready.
fn wait_ap_count(expected: usize, timeout_ms: u64) -> bool {
    let cycles_per_ms = crate::scheduler::cycles_per_us().max(1) * 1000;
    let deadline = read_tsc().wrapping_add(timeout_ms * cycles_per_ms);
    while AP_ACK_COUNT.load(Ordering::Acquire) < expected {
        if read_tsc() >= deadline {
            return false;
        }
        core::hint::spin_loop();
    }
    true
}

pub unsafe fn boot_aps(
    hhdm_offset: u64,
    topology: &crate::platform::acpi::CpuTopology,
) -> Result<(), &'static str> {
    let bsp_apic_id = get_bsp_apic_id() as u32;
    let mut targets = [0u8; crate::scheduler::percpu::MAX_CPUS];
    let mut ap_count = 0usize;
    for apic_id in topology.apic_ids[..topology.len].iter().copied() {
        if apic_id == bsp_apic_id {
            continue;
        }
        if apic_id > u8::MAX as u32 {
            return Err("boot_aps: x2APIC destination not implemented");
        }
        targets[ap_count] = apic_id as u8;
        ap_count += 1;
    }

    smp_debug!(
        "boot_aps: start desired={} available={} logical={}",
        ap_count,
        ap_count,
        topology.len
    );

    if ap_count == 0 {
        smp_debug!("boot_aps: no APs requested (logical={})", topology.len);
        return Ok(());
    }

    let src_ptr = super::ap_trampoline_bin::AP_TRAMPOLINE.as_ptr();
    let trampoline_len = super::ap_trampoline_bin::AP_TRAMPOLINE_LEN;

    if trampoline_len == 0 || trampoline_len > 512 {
        crate::serial_log!("boot_aps: trampoline size invalid ({})", trampoline_len);
        return Err("boot_aps: trampoline size invalid");
    }

    let first_byte = core::ptr::read_volatile(src_ptr);
    if first_byte != 0xEB {
        crate::serial_log!("boot_aps: trampoline corrupt byte[0]={:#04x}", first_byte);
        return Err("boot_aps: trampoline source corrupt");
    }

    smp_debug!(
        "boot_aps: copying trampoline ({} bytes) to phys 0x8000",
        trampoline_len
    );

    // Make the entire AP boot parameter region writable + executable
    // This includes: trampoline (0x8000), GDT (0x8100), parameters (0x8200-0x8220)
    for page in (0x8000..0x9000).step_by(4096) {
        force_page_writable(hhdm_offset, page as u64);
        let exec_result = force_page_executable(hhdm_offset, page as u64);
        smp_debug!(
            "boot_aps: force_page_executable({:#x}) = {}",
            page,
            exec_result
        );
    }

    let dest_ptr = (hhdm_offset + 0x8000) as *mut u8;
    core::ptr::copy_nonoverlapping(src_ptr, dest_ptr, trampoline_len);
    fence(Ordering::SeqCst);

    let verify = core::ptr::read_volatile(dest_ptr);
    if verify != 0xEB {
        crate::serial_log!("boot_aps: trampoline copy failed dest[0]={:#04x}", verify);
        return Err("boot_aps: trampoline copy failed");
    }

    // Temporary bootstrap GDT at physical address 0x8100. Keep it outside the
    // trampoline code itself; placing it at 0x8020 corrupts instructions 32..63.
    let gdt_dest = (hhdm_offset + 0x8100) as *mut u64;
    core::ptr::write_volatile(gdt_dest.add(0), 0x0000000000000000); // Null descriptor
    core::ptr::write_volatile(gdt_dest.add(1), 0x00cf9a000000ffff); // 32-bit Code (0x08)
    core::ptr::write_volatile(gdt_dest.add(2), 0x00cf92000000ffff); // 32-bit Data (0x10)
    core::ptr::write_volatile(gdt_dest.add(3), 0x00af980000000000); // 64-bit Code (0x18)

    // GDT descriptor at 0x8002 (limit = 31 bytes, base = 0x8100)
    let limit_ptr = (hhdm_offset + 0x8002) as *mut u16;
    core::ptr::write_volatile(limit_ptr, 31);
    let base_ptr = (hhdm_offset + 0x8004) as *mut u32;
    core::ptr::write_volatile(base_ptr, 0x8100);

    // Read active PML4 root (CR3)
    let mut cr3: u64;
    asm!("mov {}, cr3", out(reg) cr3, options(nomem, nostack, preserves_flags));
    smp_debug!("boot_aps: BSP CR3 = {:#x}", cr3);
    core::ptr::write_volatile((hhdm_offset + 0x8200) as *mut u64, cr3);
    core::ptr::write_volatile((hhdm_offset + 0x8218) as *mut u64, 0);

    // Read actual LAPIC ID from hardware to verify CPUID is correct
    let lapic_id = crate::interrupts::apic::get_lapic_id();
    let apic_version = crate::interrupts::apic::get_apic_version();
    smp_debug!(
        "boot_aps: LAPIC id={} version={:#x}",
        lapic_id,
        apic_version
    );

    // Check if we can actually detect multiple CPUs via CPUID
    let cpuid = unsafe { core::arch::x86_64::__cpuid(1) };
    let logical_cpus = cpuid.ebx;
    let cores_per_package = cpuid.ecx;
    smp_debug!(
        "boot_aps: CPUID EBX (logical CPUs)={:#x} ECX (cores)={:#x}",
        logical_cpus,
        cores_per_package
    );

    // All APs claim a unique slot in this contiguous bootstrap-stack arena.
    let mut stacks = alloc::vec![0u8; ap_count * 16_384];
    let stack_base = stacks.as_mut_ptr() as u64;
    core::mem::forget(stacks);
    core::ptr::write_volatile(
        (hhdm_offset + 0x8210) as *mut u64,
        ap_kernel_main as *const () as u64,
    );
    core::ptr::write_volatile((hhdm_offset + 0x8220) as *mut u64, 0);
    core::ptr::write_volatile((hhdm_offset + 0x8228) as *mut u64, stack_base);
    AP_ACK_COUNT.store(0, Ordering::Release);
    fence(Ordering::SeqCst);

    // Dispatch each architectural phase as a batch. ICR writes are serialized,
    // but AP initialization proceeds concurrently after the SIPI batch.
    for target in targets[..ap_count].iter().copied() {
        crate::trace::record(crate::trace::Event::ApInitSent, target as u64);
        crate::interrupts::apic::send_ipi(target, 0, 5);
    }
    tsc_delay_ms(10);
    for target in targets[..ap_count].iter().copied() {
        crate::interrupts::apic::send_init_deassert(target);
    }
    tsc_delay_ms(1);
    for target in targets[..ap_count].iter().copied() {
        crate::interrupts::apic::send_ipi(target, 0x08, 6);
    }
    if !wait_ap_count(ap_count, 20) {
        for target in targets[..ap_count].iter().copied() {
            crate::interrupts::apic::send_ipi(target, 0x08, 6);
        }
    }
    let booted_aps = if wait_ap_count(ap_count, 1000) {
        AP_ACK_COUNT.load(Ordering::Acquire)
    } else {
        AP_ACK_COUNT.load(Ordering::Acquire)
    };

    smp_debug!("boot_aps: finished AP wake sequence, booted={}", booted_aps);

    if booted_aps < ap_count {
        crate::serial_log!("boot_aps: FAILED booted={} needed={}", booted_aps, ap_count);
        return Err("boot_aps: failed to wake all requested Application Processors");
    }

    smp_debug!("boot_aps: success booted {} AP(s)", booted_aps);
    Ok(())
}

/// 64-bit Entry Point for booted Application Processors (APs).
#[no_mangle]
pub unsafe extern "C" fn ap_kernel_main(launch_number: u64, _bootstrap_stack_top: u64) -> ! {
    let logical_id = launch_number as usize;
    // Identity first: nearly everything below asks which CPU it is on. A
    // static, because building one on the stack could use XMM registers, which
    // are not enabled yet. `gdt::init_cpu` reloads GS, so it is bound again
    // there until the permanent block exists.
    let early = core::ptr::addr_of_mut!(EARLY_LOCALS[logical_id]);
    core::ptr::write_volatile(core::ptr::addr_of_mut!((*early).logical_id), launch_number);
    bind_gs(early);
    let apic_id = crate::interrupts::apic::get_lapic_id() as u64;
    crate::trace::record(crate::trace::Event::ApTrampoline, apic_id);
    AP_ACK_COUNT.fetch_add(1, Ordering::AcqRel);

    // Rust may use XMM registers for ordinary structure copies. Enable the
    // architectural state before the first formatting, allocation, or CpuLocal
    // construction on an AP, rather than waiting until the worker loop.
    crate::scheduler::enable_sse();

    smp_debug!(
        "ap_kernel_main: entry apic_id={} bootstrap_rsp={:#x}",
        apic_id,
        _bootstrap_stack_top
    );

    // 1. Every AP needs its own GDT/TSS and ring-transition stack.
    let transition_stack = crate::interrupts::gdt::init_cpu(logical_id);
    bind_gs(early);
    init_cpu_local_for(logical_id, apic_id, transition_stack);
    crate::interrupts::syscall::syscall_init();

    // 2. Initialize IDT for this AP core
    crate::interrupts::idt::init();

    // 3. Register this AP in the per-CPU table (logical id = apic_id on QEMU)
    crate::scheduler::percpu::init_cpu(logical_id, apic_id as u32, None);
    crate::scheduler::pcid::register_current(logical_id);

    smp_debug!("ap_kernel_main: APIC {} init done", apic_id);

    // 5. Enable local APIC interrupts for this core
    apic_enable_local();

    // 6. Increment active core count
    ACTIVE_CORES.fetch_add(1, Ordering::SeqCst);
    crate::trace::record(crate::trace::Event::ApOnline, apic_id);

    smp_debug!("ap_kernel_main: APIC {} entering run_worker", apic_id);

    // 7. Enter worker scheduling loop
    // Scheduler and deferred-work queues are indexed by the dense logical CPU
    // number. Hardware APIC IDs are routing addresses and are not guaranteed
    // to be dense (Q35 commonly numbers them 0, 2, 4, ...). Passing an APIC ID
    // here made a worker ignore work queued to its logical CPU.
    run_worker(logical_id as u8);
}

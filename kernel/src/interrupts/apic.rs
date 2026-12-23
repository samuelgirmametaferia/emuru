// src/interrupts/apic.rs

use core::sync::atomic::{AtomicU64, Ordering};

#[cfg(feature = "boot-verbose")]
macro_rules! apic_debug { ($($argument:tt)*) => { crate::serial_log!($($argument)*); } }
#[cfg(not(feature = "boot-verbose"))]
macro_rules! apic_debug {
    ($($argument:tt)*) => {{
        if false { crate::serial_log!($($argument)*); }
    }}
}

static LAPIC_BASE: AtomicU64 = AtomicU64::new(0);
/// LAPIC timer counts (divide-by-16) per millisecond, measured against the PIT.
static TIMER_COUNT_PER_MS: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);
/// TSC cycles per microsecond, measured against the PIT at the same time.
pub static PIT_TSC_PER_US: AtomicU64 = AtomicU64::new(0);

unsafe fn outb(port: u16, value: u8) {
    core::arch::asm!("out dx, al", in("dx") port, in("al") value, options(nomem, nostack, preserves_flags));
}

unsafe fn inb(port: u16) -> u8 {
    let value: u8;
    core::arch::asm!("in al, dx", in("dx") port, out("al") value, options(nomem, nostack, preserves_flags));
    value
}

/// Measures the LAPIC timer and TSC rates against PIT channel 2 (1.193182 MHz),
/// which exists on every PC-compatible platform and in QEMU. The previous fixed
/// initial count produced ~16 ms ticks under KVM and ~100 ms on real hardware.
unsafe fn calibrate_with_pit(lapic: u64) {
    const PIT_HZ: u64 = 1_193_182;
    const WINDOW_MS: u64 = 20;
    let count = (PIT_HZ * WINDOW_MS / 1000) as u16;
    // Gate channel 2 on, speaker off.
    outb(0x61, (inb(0x61) & !0x02) | 0x01);
    // Channel 2, lobyte/hibyte, mode 0 (interrupt on terminal count), binary.
    outb(0x43, 0xb0);
    outb(0x42, (count & 0xff) as u8);
    outb(0x42, (count >> 8) as u8);
    // One-shot LAPIC count-down from the maximum.
    write_reg(lapic, 0x3E0, 0x03);
    write_reg(lapic, 0x320, 1 << 16); // masked, one-shot
    write_reg(lapic, 0x380, u32::MAX);
    let tsc_start = crate::scheduler::executor::read_tsc();
    // Restart the gate so the countdown begins now.
    let gate = inb(0x61);
    outb(0x61, gate & !0x01);
    outb(0x61, gate | 0x01);
    let mut spins = 0u64;
    while inb(0x61) & 0x20 == 0 {
        spins += 1;
        if spins > 200_000_000 {
            break;
        }
    }
    let tsc_end = crate::scheduler::executor::read_tsc();
    let remaining = read_reg(lapic, 0x390);
    let elapsed_counts = (u32::MAX - remaining) as u64;
    let per_ms = (elapsed_counts / WINDOW_MS).clamp(1000, u32::MAX as u64) as u32;
    TIMER_COUNT_PER_MS.store(per_ms, Ordering::Release);
    PIT_TSC_PER_US.store(
        (tsc_end - tsc_start) / (WINDOW_MS * 1000),
        Ordering::Release,
    );
}

/// This CPU's next 1 kHz tick, and what its timer is set to now (TSC).
static NEXT_TICK: [AtomicU64; MAX_CPUS] = [const { AtomicU64::new(0) }; MAX_CPUS];
static ARMED: [AtomicU64; MAX_CPUS] = [const { AtomicU64::new(0) }; MAX_CPUS];
const MAX_CPUS: usize = crate::scheduler::percpu::MAX_CPUS;

/// Starts this CPU's timer. It is one-shot and re-armed at every expiry for
/// whichever comes first, the next 1 kHz scheduler tick or a sleep that ends
/// before it, so a wake-up is late by the interrupt and not by up to a tick.
unsafe fn start_timer(lapic: u64) {
    write_reg(lapic, 0x3E0, 0x03);
    write_reg(lapic, 0x320, 32);
    let cpu = crate::scheduler::percpu::cpu_id();
    let now = crate::scheduler::executor::read_tsc();
    NEXT_TICK[cpu].store(now + tick_cycles(), Ordering::Release);
    arm(cpu, now, now + tick_cycles());
}

fn tick_cycles() -> u64 {
    PIT_TSC_PER_US.load(Ordering::Relaxed).max(1) * 1000
}

unsafe fn arm(cpu: usize, now: u64, at: u64) {
    ARMED[cpu].store(at, Ordering::Release);
    let per_ms = (TIMER_COUNT_PER_MS.load(Ordering::Relaxed) as u64).max(1);
    let count = (at.saturating_sub(now) * per_ms).div_ceil(tick_cycles());
    write_reg(
        LAPIC_BASE.load(Ordering::Relaxed),
        0x380,
        count.clamp(1, u32::MAX as u64) as u32,
    );
}

/// Called first in the timer interrupt: whether a scheduler tick is due (the
/// expiry may instead be for a sleep).
pub fn tick_due() -> bool {
    let cpu = crate::scheduler::percpu::cpu_id();
    let now = crate::scheduler::executor::read_tsc();
    let next = NEXT_TICK[cpu].load(Ordering::Relaxed);
    if now < next {
        return false;
    }
    // Keep the phase, but do not replay ticks lost to a stall.
    let following = next + tick_cycles();
    NEXT_TICK[cpu].store(
        if following > now {
            following
        } else {
            now + tick_cycles()
        },
        Ordering::Relaxed,
    );
    true
}

/// Called last in the timer interrupt.
pub unsafe fn rearm() {
    let cpu = crate::scheduler::percpu::cpu_id();
    let deadline = crate::sleep::nearest_deadline_tsc();
    arm(
        cpu,
        crate::scheduler::executor::read_tsc(),
        NEXT_TICK[cpu].load(Ordering::Relaxed).min(deadline),
    );
}

/// Makes sure this CPU's timer fires by `deadline`. Interrupts are masked.
pub unsafe fn arm_by(deadline: u64) {
    let cpu = crate::scheduler::percpu::cpu_id();
    if ARMED[cpu].load(Ordering::Relaxed) > deadline {
        arm(cpu, crate::scheduler::executor::read_tsc(), deadline);
    }
}

unsafe fn get_apic_base() -> u64 {
    let low: u32;
    let high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0x1B, out("eax") low, out("edx") high);
    (((high as u64) << 32) | (low as u64)) & 0xFFFFF000
}

unsafe fn read_reg(apic_base: u64, offset: u32) -> u32 {
    core::ptr::read_volatile((apic_base + offset as u64) as *const u32)
}

unsafe fn write_reg(apic_base: u64, offset: u32, val: u32) {
    core::ptr::write_volatile((apic_base + offset as u64) as *mut u32, val);
}

pub unsafe fn init(hhdm_offset: u64) {
    let apic_phys = get_apic_base();
    let lapic_virt = apic_phys + hhdm_offset;
    LAPIC_BASE.store(lapic_virt, Ordering::Release);

    // 1. Enable APIC globally via MSR (ensure bit 11 is set)
    let mut low: u32;
    let mut high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0x1B, out("eax") low, out("edx") high);
    apic_debug!("APIC: IA32_APIC_BASE before = {:#x}", low as u64);
    if (low & (1 << 11)) == 0 {
        core::arch::asm!("wrmsr", in("ecx") 0x1B, in("eax") low | (1 << 11), in("edx") high);
        apic_debug!("APIC: enabled APIC via IA32_APIC_BASE");
    }
    core::arch::asm!("rdmsr", in("ecx") 0x1B, out("eax") low, out("edx") high);
    apic_debug!("APIC: IA32_APIC_BASE after = {:#x}", low as u64);

    // 2. Set Spurious Interrupt Vector Register (SVR, offset 0xF0)
    // Vector 255 (0xFF) + bit 8 (APIC Software Enable)
    let svr_before = read_reg(lapic_virt, 0xF0);
    write_reg(lapic_virt, 0xF0, svr_before | 0x1FF);
    let svr_after = read_reg(lapic_virt, 0xF0);
    apic_debug!("APIC: SVR before={:#x} after={:#x}", svr_before, svr_after);

    // Route the legacy 8259 PIC through the BSP's LINT0 pin in virtual-wire
    // mode. Firmware is not required to leave this programmed after
    // ExitBootServices, and both QEMU and UTM may otherwise render a live shell
    // whose PS/2 keyboard IRQs never reach vector 33.
    const LVT_DELIVERY_EXTINT: u32 = 0b111 << 8;
    write_reg(lapic_virt, 0x350, LVT_DELIVERY_EXTINT);

    // 3. Initialize the LAPIC timer at a calibrated 1 kHz.
    calibrate_with_pit(lapic_virt);
    crate::serial_log!(
        "APIC: timer calibrated against PIT: {} counts/ms, TSC {} cycles/us",
        TIMER_COUNT_PER_MS.load(Ordering::Acquire),
        PIT_TSC_PER_US.load(Ordering::Acquire)
    );
    start_timer(lapic_virt);

    // Mask APIC LVT Error Register (offset 0x370) to prevent delivery error interrupts
    write_reg(lapic_virt, 0x370, 0x10000);
}

#[inline]
pub unsafe fn lapic_eoi() {
    let lapic_base = LAPIC_BASE.load(Ordering::Relaxed);
    if lapic_base != 0 {
        core::ptr::write_volatile((lapic_base + 0xB0) as *mut u32, 0);
    }
}

/// Sends an Inter-Processor Interrupt (IPI) using the Local APIC ICR registers.
const ICR_DELIVERY_STATUS: u32 = 1 << 12;
const ICR_LEVEL_ASSERT: u32 = 1 << 14;
const ICR_TRIGGER_LEVEL: u32 = 1 << 15;
const ICR_DESTINATION_SHORTHAND_ALL_EXCLUDING_SELF: u32 = 0b11 << 18;

pub unsafe fn send_ipi(apic_id: u8, vector: u8, delivery_mode: u8) {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        crate::serial_log!("APIC: send_ipi called with lapic_base=0");
        return;
    }

    apic_debug!("APIC: send_ipi - waiting for delivery status clear");
    // Wait until delivery status bit (bit 12) is clear before dispatch
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }
    apic_debug!("APIC: send_ipi - delivery status clear, writing ICR High");

    // In xAPIC mode the physical destination occupies bits 56..63 of the
    // 64-bit ICR, i.e. bits 24..31 of ICR_HIGH.
    let icr_high = (apic_id as u32) << 24;
    write_reg(lapic_base, 0x310, icr_high);

    // Verify the write by reading back
    let actual_icr_high = read_reg(lapic_base, 0x310);
    apic_debug!(
        "APIC: ICR High write verification: expected={:#x} actual={:#x}",
        icr_high,
        actual_icr_high
    );

    apic_debug!("APIC: send_ipi - constructing ICR Low");
    // Preserve upper bits of ICR low (destination mode, etc.) and set delivery flags
    let current_icr_low = read_reg(lapic_base, 0x300);
    let mut icr_low =
        (current_icr_low & 0xFFF00000) | (vector as u32) | ((delivery_mode as u32) << 8);

    // Ensure destination mode is physical (bit 11 = 0)
    icr_low &= !(1 << 11);

    if delivery_mode == 5 {
        // INIT IPI must be level-triggered and asserted
        icr_low |= ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL;
    }

    apic_debug!(
        "APIC: send_ipi - ICR Low constructed: {:#x} (dest mode: physical)",
        icr_low
    );

    apic_debug!("APIC: send_ipi - writing ICR Low");
    write_reg(lapic_base, 0x300, icr_low);

    apic_debug!(
        "APIC: send_ipi apic_id={} vector={} mode={} icr_low={:#x} icr_high={:#x}",
        apic_id,
        vector,
        delivery_mode,
        icr_low,
        icr_high
    );

    apic_debug!("APIC: send_ipi - waiting for delivery completion");
    // Wait for delivery to complete to avoid command overwrite
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }
    apic_debug!("APIC: send_ipi - delivery complete");

    // Check for delivery errors (must write 0 to ESR first to clear and re-arm)
    write_reg(lapic_base, 0x280, 0);
    let error_status = read_reg(lapic_base, 0x280);
    if error_status != 0 {
        crate::serial_log!("APIC: Error Status Register = {:#x}", error_status);
    }
}

/// Low-overhead fixed IPI for hot-path deferred-work doorbells.
pub unsafe fn send_fixed_ipi(apic_id: u8, vector: u8) -> bool {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 || vector < 32 {
        return false;
    }
    let mut spins = 0u32;
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        spins += 1;
        if spins == 1_000_000 {
            return false;
        }
        core::hint::spin_loop();
    }
    // Not waited for: the next sender does that, and reading the register back
    // is another trip to the hypervisor.
    write_reg(lapic_base, 0x310, (apic_id as u32) << 24);
    write_reg(lapic_base, 0x300, vector as u32);
    true
}

/// Sends a fixed-delivery IPI to the current logical processor without logging.
/// Used by low-level interrupt-route tests and local deferred-work kicks.
pub unsafe fn send_self_ipi(vector: u8) -> bool {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 || vector < 32 {
        return false;
    }
    let mut spins = 0u32;
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        spins += 1;
        if spins == 1_000_000 {
            return false;
        }
        core::hint::spin_loop();
    }
    write_reg(lapic_base, 0x300, vector as u32 | (1 << 18));
    spins = 0;
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        spins += 1;
        if spins == 1_000_000 {
            return false;
        }
        core::hint::spin_loop();
    }
    true
}

/// Sends an IPI to all APs excluding self using destination shorthand.
pub unsafe fn send_ipi_all_excluding_self(vector: u8, delivery_mode: u8) {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        crate::serial_log!("APIC: send_ipi_all_excluding_self called with lapic_base=0");
        return;
    }

    // Wait until delivery status bit (bit 12) is clear before dispatch
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }

    // Clear ICR High (not used with shorthand)
    write_reg(lapic_base, 0x310, 0);

    // Construct delivery flags with shorthand "all excluding self"
    let mut icr_low = (vector as u32)
        | ((delivery_mode as u32) << 8)
        | ICR_DESTINATION_SHORTHAND_ALL_EXCLUDING_SELF;
    if delivery_mode == 5 {
        // INIT IPI must be level-triggered and asserted
        icr_low |= ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL;
    }

    apic_debug!(
        "APIC: send_ipi_all_excluding_self vector={} mode={} icr_low={:#x}",
        vector,
        delivery_mode,
        icr_low
    );

    write_reg(lapic_base, 0x300, icr_low);

    // Wait for delivery to complete
    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }

    // Check for delivery errors (must write 0 to ESR first to clear and re-arm)
    write_reg(lapic_base, 0x280, 0);
    let error_status = read_reg(lapic_base, 0x280);
    if error_status != 0 {
        crate::serial_log!("APIC: Error Status Register = {:#x}", error_status);
    }
}

/// De-assert INIT for all APs excluding self.
pub unsafe fn send_init_deassert_all_excluding_self() {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        return;
    }

    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }

    write_reg(lapic_base, 0x310, 0);

    // INIT (mode 5), level de-assert (bit 14 clear), level-triggered (bit 15 set), all excluding self
    let icr_low = (5u32 << 8) | ICR_TRIGGER_LEVEL | ICR_DESTINATION_SHORTHAND_ALL_EXCLUDING_SELF;
    apic_debug!(
        "APIC: send_init_deassert_all_excluding_self icr_low={:#x}",
        icr_low
    );
    write_reg(lapic_base, 0x300, icr_low);

    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }
}

/// De-assert a level-triggered INIT IPI (required before SIPI per Intel SDM).
pub unsafe fn send_init_deassert(apic_id: u8) {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        return;
    }

    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }

    let icr_high = (apic_id as u32) << 24;
    write_reg(lapic_base, 0x310, icr_high);

    // Preserve upper bits of ICR low and set INIT de-assert flags
    let current_icr_low = read_reg(lapic_base, 0x300);
    let icr_low = (current_icr_low & 0xFFF00000) | (5u32 << 8) | ICR_TRIGGER_LEVEL;
    apic_debug!(
        "APIC: send_init_deassert apic_id={} icr_low={:#x} icr_high={:#x}",
        apic_id,
        icr_low,
        icr_high
    );
    write_reg(lapic_base, 0x300, icr_low);

    while (read_reg(lapic_base, 0x300) & ICR_DELIVERY_STATUS) != 0 {
        core::hint::spin_loop();
    }
}

/// Reads the Local APIC ID from the LAPIC ID register.
pub unsafe fn get_lapic_id() -> u8 {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        return 0;
    }
    ((read_reg(lapic_base, 0x020) >> 24) & 0xFF) as u8
}

/// Returns the virtual base address of the Local APIC.
pub fn get_lapic_base() -> u64 {
    LAPIC_BASE.load(Ordering::Acquire)
}

/// Reads the APIC version to verify APIC is present.
pub unsafe fn get_apic_version() -> u32 {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        return 0;
    }
    let version = read_reg(lapic_base, 0x030);
    apic_debug!("APIC: APIC version register = {:#x}", version);
    version
}

/// Software-enables the local APIC for secondary cores (APs).
pub unsafe fn apic_enable_local() {
    let lapic_base = LAPIC_BASE.load(Ordering::Acquire);
    if lapic_base == 0 {
        return;
    }

    // Enable APIC globally via MSR (ensure bit 11 is set)
    let low: u32;
    let high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0x1B, out("eax") low, out("edx") high);
    if (low & (1 << 11)) == 0 {
        core::arch::asm!("wrmsr", in("ecx") 0x1B, in("eax") low | (1 << 11), in("edx") high);
    }

    // Set Spurious Interrupt Vector Register (SVR, offset 0xF0) to enable APIC
    write_reg(lapic_base, 0xF0, read_reg(lapic_base, 0xF0) | 0x1FF);

    // Mask APIC LVT Error Register (offset 0x370) to prevent delivery error interrupts
    write_reg(lapic_base, 0x370, 0x10000);

    // Every CPU ticks at the same calibrated rate so timeouts and preemption
    // work wherever a task runs.
    start_timer(lapic_base);
}

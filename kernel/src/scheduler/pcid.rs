//! Process-context identifiers for retaining address-space translations across
//! scheduler switches. PCID 0 remains the kernel/compatibility context.

use core::sync::atomic::{AtomicBool, AtomicU16, AtomicU64, Ordering};

const CR4_PCIDE: u64 = 1 << 17;
const CR3_NO_FLUSH: u64 = 1 << 63;
const CR3_ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
const CR3_PCID_MASK: u64 = 0x0fff;
const MAX_PCID: u16 = 0x0fff;
const SEEN_SLOTS_PER_CPU: usize = 16;
const EMPTY_PCID: u16 = u16::MAX;
const SHOOTDOWN_VECTOR: u8 = 130;
const SHOOTDOWN_TIMEOUT_US: u64 = 1_000_000;

struct SeenContext {
    pcid: AtomicU16,
    generation: AtomicU64,
}

impl SeenContext {
    const fn new() -> Self {
        Self {
            pcid: AtomicU16::new(EMPTY_PCID),
            generation: AtomicU64::new(0),
        }
    }
}

static PCID_ENABLED: AtomicBool = AtomicBool::new(false);
static NEXT_PCID: AtomicU16 = AtomicU16::new(1);
static GENERATION: [AtomicU64; 4096] = [const { AtomicU64::new(0) }; 4096];
static SEEN: [SeenContext; crate::scheduler::percpu::MAX_CPUS * SEEN_SLOTS_PER_CPU] =
    [const { SeenContext::new() }; crate::scheduler::percpu::MAX_CPUS * SEEN_SLOTS_PER_CPU];
static SHOOTDOWN_BUSY: AtomicBool = AtomicBool::new(false);
static SHOOTDOWN_SEQUENCE: AtomicU64 = AtomicU64::new(0);
static REQUEST_ROOT: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];
static REQUEST_GENERATION: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];
static REQUEST_SEQUENCE: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];
static ACK_SEQUENCE: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];
static ACTIVE_ROOT: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];

struct ShootdownGuard {
    interrupts_were_enabled: bool,
}

impl Drop for ShootdownGuard {
    fn drop(&mut self) {
        SHOOTDOWN_BUSY.store(false, Ordering::Release);
        unsafe { crate::sync::restore_interrupts(self.interrupts_were_enabled) };
    }
}

fn acquire_shootdown() -> ShootdownGuard {
    loop {
        let interrupts_were_enabled = crate::sync::disable_interrupts();
        if SHOOTDOWN_BUSY
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_ok()
        {
            return ShootdownGuard {
                interrupts_were_enabled,
            };
        }
        // Never spin with interrupts disabled: the current CPU may itself be
        // an acknowledgement target for the owner of the protocol.
        unsafe { crate::sync::restore_interrupts(interrupts_were_enabled) };
        core::hint::spin_loop();
    }
}

/// Enables PCID on the calling CPU when the architectural feature is present.
/// The boot kernel always uses PCID 0, satisfying CR4.PCIDE's requirement that
/// CR3 bits 11:0 are clear at the point the feature is enabled.
pub unsafe fn enable_local() -> bool {
    let feature = core::arch::x86_64::__cpuid(1);
    if feature.ecx & (1 << 17) == 0 {
        return false;
    }

    let mut cr3: u64;
    core::arch::asm!("mov {}, cr3", out(reg) cr3, options(nomem, nostack, preserves_flags));
    if cr3 & CR3_PCID_MASK != 0 {
        return false;
    }

    let mut cr4: u64;
    core::arch::asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
    cr4 |= CR4_PCIDE;
    core::arch::asm!("mov cr4, {}", in(reg) cr4, options(nostack, preserves_flags));
    PCID_ENABLED.store(true, Ordering::Release);
    true
}

#[inline]
pub fn enabled() -> bool {
    PCID_ENABLED.load(Ordering::Acquire)
}

pub fn allocated() -> u16 {
    NEXT_PCID
        .load(Ordering::Relaxed)
        .saturating_sub(1)
        .min(MAX_PCID)
}

/// Allocates a boot-lifetime-unique PCID. IDs are deliberately never reused:
/// reuse requires a completed all-CPU invalidation protocol. Exhaustion safely
/// returns PCID 0, retaining ordinary CR3 flush semantics.
pub fn allocate() -> u16 {
    if !enabled() {
        return 0;
    }
    NEXT_PCID
        .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |next| {
            (next <= MAX_PCID).then_some(next + 1)
        })
        .ok()
        .filter(|id| *id != 0)
        .unwrap_or(0)
}

#[inline]
pub const fn compose(root: u64, pcid: u16) -> u64 {
    (root & CR3_ADDRESS_MASK) | (pcid as u64 & CR3_PCID_MASK)
}

#[inline]
pub const fn address(value: u64) -> u64 {
    value & CR3_ADDRESS_MASK
}

#[inline]
pub const fn id(value: u64) -> u16 {
    (value & CR3_PCID_MASK) as u16
}

#[inline]
fn seen_slot(pcid: usize) -> &'static SeenContext {
    let cpu = crate::scheduler::percpu::try_cpu_id().unwrap_or(0);
    &SEEN[cpu.min(crate::scheduler::percpu::MAX_CPUS - 1) * SEEN_SLOTS_PER_CPU
        + pcid % SEEN_SLOTS_PER_CPU]
}

#[inline]
fn context_seen(pcid: usize, generation: u64) -> bool {
    let slot = seen_slot(pcid);
    slot.pcid.load(Ordering::Acquire) == pcid as u16
        && slot.generation.load(Ordering::Acquire) == generation
}

#[inline]
fn note_seen(pcid: usize, generation: u64) {
    let slot = seen_slot(pcid);
    slot.generation.store(generation, Ordering::Release);
    slot.pcid.store(pcid as u16, Ordering::Release);
}

/// The boot (kernel-only) root. A CPU with no scheduled thread runs on it, so
/// a CPU going idle never keeps a dead process's page tables loaded.
static KERNEL_ROOT: AtomicU64 = AtomicU64::new(0);

pub fn kernel_root() -> u64 {
    KERNEL_ROOT.load(Ordering::Acquire)
}

/// True while any CPU has `root` (address bits) loaded in CR3.
pub fn root_in_use(root: u64) -> bool {
    let root = root & CR3_ADDRESS_MASK;
    ACTIVE_ROOT
        .iter()
        .any(|slot| slot.load(Ordering::Acquire) & CR3_ADDRESS_MASK == root)
}

pub unsafe fn register_current(cpu: usize) {
    let mut current: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current, options(nomem, nostack, preserves_flags));
    let _ = KERNEL_ROOT.compare_exchange(
        0,
        current & CR3_ADDRESS_MASK,
        Ordering::AcqRel,
        Ordering::Acquire,
    );
    if let Some(slot) = ACTIVE_ROOT.get(cpu) {
        slot.store(
            current & (CR3_ADDRESS_MASK | CR3_PCID_MASK),
            Ordering::Release,
        );
    }
}

/// Installs an address space. A nonzero, never-reused PCID permits the target's
/// cached translations to survive; PCID 0 follows the legacy flushing path.
#[inline]
pub unsafe fn switch_to(target: u64) {
    if target == 0 {
        return;
    }
    let mut current: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current, options(nomem, nostack, preserves_flags));
    let current = current & (CR3_ADDRESS_MASK | CR3_PCID_MASK);
    let target = target & (CR3_ADDRESS_MASK | CR3_PCID_MASK);
    let target_pcid = id(target) as usize;
    let cpu = crate::scheduler::percpu::try_cpu_id().unwrap_or(0);
    let generation = GENERATION[target_pcid].load(Ordering::Acquire);
    if target_pcid == 0 {
        if current != target {
            core::arch::asm!("mov cr3, {}", in(reg) address(target), options(nostack, preserves_flags));
        }
        ACTIVE_ROOT[cpu].store(target, Ordering::Release);
        if GENERATION[target_pcid].load(Ordering::Acquire) != generation {
            core::arch::asm!("mov cr3, {}", in(reg) address(target), options(nostack, preserves_flags));
        }
        return;
    }

    let retain = enabled() && context_seen(target_pcid, generation);
    if current == target && retain {
        ACTIVE_ROOT[cpu].store(target, Ordering::Release);
        return;
    }
    let write = if retain {
        target | CR3_NO_FLUSH
    } else if enabled() {
        // Bit 63 clear invalidates only this PCID while preserving translations
        // belonging to other process contexts.
        target
    } else {
        address(target)
    };
    core::arch::asm!("mov cr3, {}", in(reg) write, options(nostack, preserves_flags));
    note_seen(target_pcid, generation);
    ACTIVE_ROOT[cpu].store(target, Ordering::Release);

    // Close the race with an edit that sampled CPU residency immediately
    // before this CPU published the newly active CR3.
    let latest = GENERATION[target_pcid].load(Ordering::Acquire);
    if latest != generation {
        core::arch::asm!("mov cr3, {}", in(reg) target, options(nostack, preserves_flags));
        note_seen(target_pcid, latest);
    }
}

pub fn mapping_generation(tagged_root: u64) -> u64 {
    GENERATION[id(tagged_root) as usize].load(Ordering::Acquire)
}

/// Invalidates one mapping when the edited address space is active locally and
/// advances the generation consumed by the batched remote shootdown wrapper.
#[inline]
pub unsafe fn invalidate_local_if_active(tagged_root: u64, address: u64) {
    let pcid = id(tagged_root) as usize;
    let generation = GENERATION[pcid]
        .fetch_add(1, Ordering::AcqRel)
        .wrapping_add(1);
    let mut current: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current, options(nomem, nostack, preserves_flags));
    let mask = CR3_ADDRESS_MASK | CR3_PCID_MASK;
    if current & mask == tagged_root & mask {
        core::arch::asm!("invlpg [{}]", in(reg) address, options(nostack, preserves_flags));
        if pcid != 0 {
            note_seen(pcid, generation);
        }
    }
}

/// Flushes the changed context on every online CPU and waits for explicit
/// acknowledgement. Callers invoke this only after releasing page-table arena
/// locks, preventing an IRQ-disabled lock waiter from blocking the protocol.
pub unsafe fn synchronize(tagged_root: u64, generation: u64) {
    synchronize_inner(tagged_root, generation, false);
}

unsafe fn synchronize_inner(tagged_root: u64, generation: u64, force_all: bool) {
    let _serialization = acquire_shootdown();
    let local_cpu = crate::scheduler::percpu::try_cpu_id().unwrap_or(0);
    let sequence = SHOOTDOWN_SEQUENCE
        .fetch_add(1, Ordering::Relaxed)
        .wrapping_add(1);
    let mut targets = [false; crate::scheduler::percpu::MAX_CPUS];
    for cpu in 0..crate::scheduler::percpu::MAX_CPUS {
        if cpu == local_cpu
            || !crate::scheduler::percpu::is_cpu_online(cpu)
            || (!force_all
                && ACTIVE_ROOT[cpu].load(Ordering::Acquire)
                    != (tagged_root & (CR3_ADDRESS_MASK | CR3_PCID_MASK)))
        {
            continue;
        }
        REQUEST_ROOT[cpu].store(tagged_root, Ordering::Relaxed);
        REQUEST_GENERATION[cpu].store(generation, Ordering::Relaxed);
        REQUEST_SEQUENCE[cpu].store(sequence, Ordering::Release);
        targets[cpu] = true;
    }

    // Publish every request before sending, allowing remote invalidations to
    // execute in parallel while the local APIC serializes only ICR writes.
    for cpu in 0..crate::scheduler::percpu::MAX_CPUS {
        if targets[cpu]
            && !crate::interrupts::apic::send_fixed_ipi(
                crate::scheduler::percpu::get_apic_id(cpu) as u8,
                SHOOTDOWN_VECTOR,
            )
        {
            panic!("TLB shootdown IPI delivery failed");
        }
    }

    let deadline = crate::scheduler::executor::read_tsc().saturating_add(
        crate::scheduler::cycles_per_us()
            .max(1)
            .saturating_mul(SHOOTDOWN_TIMEOUT_US),
    );
    for cpu in 0..crate::scheduler::percpu::MAX_CPUS {
        if !targets[cpu] {
            continue;
        }
        while ACK_SEQUENCE[cpu].load(Ordering::Acquire) != sequence {
            if crate::scheduler::executor::read_tsc() >= deadline {
                panic!("TLB shootdown acknowledgement timed out");
            }
            core::hint::spin_loop();
        }
    }
}

/// Runs on the target CPU with interrupts masked by the interrupt gate.
pub unsafe fn handle_shootdown() {
    let cpu = crate::scheduler::percpu::cpu_id();
    let sequence = REQUEST_SEQUENCE[cpu].load(Ordering::Acquire);
    let tagged_root = REQUEST_ROOT[cpu].load(Ordering::Relaxed);
    let generation = REQUEST_GENERATION[cpu].load(Ordering::Relaxed);
    let mut current: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current, options(nomem, nostack, preserves_flags));
    let mask = CR3_ADDRESS_MASK | CR3_PCID_MASK;
    if current & mask == tagged_root & mask {
        let flush = if enabled() {
            tagged_root & mask
        } else {
            address(tagged_root)
        };
        core::arch::asm!("mov cr3, {}", in(reg) flush, options(nostack, preserves_flags));
        let pcid = id(tagged_root) as usize;
        if pcid != 0 {
            note_seen(pcid, generation);
        }
    }
    ACK_SEQUENCE[cpu].store(sequence, Ordering::Release);
}

#[cfg(feature = "boot-tests")]
pub fn allocation_self_test() {
    assert_eq!(address(compose(0x1234_5000, 7)), 0x1234_5000);
    assert_eq!(id(compose(0x1234_5000, 7)), 7);
}

#[cfg(feature = "boot-tests")]
pub unsafe fn shootdown_self_test() {
    let mut current: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current, options(nomem, nostack, preserves_flags));
    invalidate_local_if_active(current, 0x0000_4000_0000_0000);
    synchronize(current, mapping_generation(current));

    // Compare the address-space-aware path with the former machine-wide
    // broadcast for an inactive context. This is a TCG microbenchmark, not a
    // claim about KVM or physical-controller latency.
    const ITERATIONS: u64 = 16;
    let inactive = (address(current) ^ 0x1000) | id(current) as u64;
    let generation = mapping_generation(inactive);
    let targeted_start = crate::scheduler::executor::read_tsc();
    for _ in 0..ITERATIONS {
        synchronize_inner(inactive, generation, false);
    }
    let targeted = crate::scheduler::executor::read_tsc().saturating_sub(targeted_start);
    let broadcast_start = crate::scheduler::executor::read_tsc();
    for _ in 0..ITERATIONS {
        synchronize_inner(inactive, generation, true);
    }
    let broadcast = crate::scheduler::executor::read_tsc().saturating_sub(broadcast_start);
    let speedup = broadcast.saturating_sub(targeted).saturating_mul(100) / broadcast.max(1);
    crate::serial_log!(
        "TLB_SHOOTDOWN_BENCH iterations={} targeted_cycles={} broadcast_cycles={} speedup={}pct",
        ITERATIONS,
        targeted,
        broadcast,
        speedup,
    );
}

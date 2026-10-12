// src/sync/mod.rs

pub mod spinlock;

pub use spinlock::{IrqGuard, IrqSafeSpinlock, Spinlock, SpinlockGuard};

/// Disables CPU interrupts on the local core (`cli`) and returns whether
/// interrupts were previously enabled.
///
/// Reads bit 9 of RFLAGS (Interrupt Flag) before clearing it.
#[inline(always)]
pub fn disable_interrupts() -> bool {
    let rflags: u64;
    unsafe {
        core::arch::asm!(
            "pushfq",
            "pop {}",
            "cli",
            out(reg) rflags,
            options(nomem, preserves_flags)
        );
    }
    (rflags & (1 << 9)) != 0
}

/// Restores CPU interrupt state on the local core.
///
/// Re-enables interrupts (`sti`) only if `was_enabled` is true.
///
/// # Safety
/// The caller must ensure that restoring interrupts at this execution point is safe
/// and will not violate active spinlock guards or critical section boundaries.
#[inline(always)]
pub unsafe fn restore_interrupts(was_enabled: bool) {
    if was_enabled {
        core::arch::asm!("sti", options(nomem, preserves_flags));
    }
}

/// Checks if CPU interrupts are currently enabled on the local core.
#[inline(always)]
pub fn interrupts_enabled() -> bool {
    let rflags: u64;
    unsafe {
        core::arch::asm!(
            "pushfq",
            "pop {}",
            out(reg) rflags,
            options(nomem, preserves_flags)
        );
    }
    (rflags & (1 << 9)) != 0
}

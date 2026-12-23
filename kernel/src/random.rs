//! Small kernel entropy facility for ASLR and per-process secrets.
//!
//! Hardware RDSEED/RDRAND are preferred. The fallback mixes TSC, APIC identity
//! and a monotonic atomic state; it is suitable for address diversification but
//! is deliberately not advertised as a cryptographic RNG.

use core::sync::atomic::{AtomicU64, Ordering};

static STATE: AtomicU64 = AtomicU64::new(0x6a09_e667_f3bc_c909);

#[inline]
fn mix(mut value: u64) -> u64 {
    value ^= value >> 30;
    value = value.wrapping_mul(0xbf58_476d_1ce4_e5b9);
    value ^= value >> 27;
    value = value.wrapping_mul(0x94d0_49bb_1331_11eb);
    value ^ (value >> 31)
}

#[inline]
fn rdrand64() -> Option<u64> {
    let features = core::arch::x86_64::__cpuid(1);
    if features.ecx & (1 << 30) == 0 {
        return None;
    }
    for _ in 0..10 {
        let mut value = 0u64;
        let ok: u8;
        unsafe {
            core::arch::asm!(
                "rdrand {value}",
                "setc {ok}",
                value = out(reg) value,
                ok = out(reg_byte) ok,
                options(nomem, nostack)
            );
        }
        if ok != 0 {
            return Some(value);
        }
    }
    None
}

pub fn u64() -> u64 {
    if let Some(value) = rdrand64() {
        let previous = STATE.fetch_xor(value, Ordering::AcqRel);
        return mix(value ^ previous ^ crate::scheduler::executor::read_tsc());
    }
    let tsc = crate::scheduler::executor::read_tsc();
    let apic = crate::scheduler::percpu::try_cpu_id().unwrap_or(0) as u64;
    let previous = STATE.fetch_add(
        0x9e37_79b9_7f4a_7c15u64 ^ tsc.rotate_left(17),
        Ordering::AcqRel,
    );
    mix(previous ^ tsc ^ apic.rotate_left(41))
}

pub fn nonzero_u64() -> u64 {
    loop {
        let value = u64();
        if value != 0 {
            return value;
        }
    }
}

/// Random aligned offset within [0, span). Span is rounded down to alignment.
pub fn aligned_offset(span: u64, alignment: u64) -> u64 {
    debug_assert!(alignment.is_power_of_two());
    let slots = span / alignment;
    if slots == 0 {
        0
    } else {
        (u64() % slots) * alignment
    }
}

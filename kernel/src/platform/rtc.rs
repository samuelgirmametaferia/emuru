//! CMOS real-time clock: wall-clock time read once and extended by the TSC.

use core::sync::atomic::{AtomicU64, Ordering};

static BOOT_UNIX: AtomicU64 = AtomicU64::new(0);
static BOOT_US: AtomicU64 = AtomicU64::new(0);

unsafe fn cmos(register: u8) -> u8 {
    let value: u8;
    core::arch::asm!("out 0x70, al", in("al") register, options(nomem, nostack, preserves_flags));
    core::arch::asm!("in al, 0x71", out("al") value, options(nomem, nostack, preserves_flags));
    value
}

fn days_from_civil(year: i64, month: i64, day: i64) -> i64 {
    let y = if month <= 2 { year - 1 } else { year };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = (month + 9) % 12;
    let doy = (153 * mp + 2) / 5 + day - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

unsafe fn read_once() -> u64 {
    while cmos(0x0a) & 0x80 != 0 {
        core::hint::spin_loop();
    }
    let mut second = cmos(0x00) as i64;
    let mut minute = cmos(0x02) as i64;
    let mut hour = cmos(0x04) as i64;
    let mut day = cmos(0x07) as i64;
    let mut month = cmos(0x08) as i64;
    let mut year = cmos(0x09) as i64;
    let status_b = cmos(0x0b);
    if status_b & 0x04 == 0 {
        let bcd = |v: i64| (v & 0x0f) + (v >> 4) * 10;
        second = bcd(second);
        minute = bcd(minute);
        hour = bcd(hour & 0x7f) | (hour & 0x80);
        day = bcd(day);
        month = bcd(month);
        year = bcd(year);
    }
    if status_b & 0x02 == 0 && hour & 0x80 != 0 {
        hour = ((hour & 0x7f) + 12) % 24;
    }
    year += 2000;
    let days = days_from_civil(year, month, day);
    (days * 86400 + hour * 3600 + minute * 60 + second).max(0) as u64
}

/// Seconds since the Unix epoch (UTC).
pub fn unix_seconds() -> u64 {
    if BOOT_UNIX.load(Ordering::Acquire) == 0 {
        let now = unsafe { read_once() };
        BOOT_US.store(crate::sleep::now_us(), Ordering::Release);
        BOOT_UNIX.store(now.max(1), Ordering::Release);
    }
    BOOT_UNIX.load(Ordering::Acquire)
        + (crate::sleep::now_us() - BOOT_US.load(Ordering::Acquire)) / 1_000_000
}

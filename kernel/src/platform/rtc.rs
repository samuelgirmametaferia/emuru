//! Wall-clock time: set once at boot and extended by the TSC.
//!
//! The clock normally comes from a driver outside the kernel
//! (/system/drivers/rtc.wasm reads the CMOS through port capabilities and
//! submits CLOCK_SET). If no driver has set it when someone first asks, the
//! kernel reads the CMOS itself, so a missing or faulty driver cannot leave
//! the system without a clock.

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
    let raw = [
        cmos(0x00),
        cmos(0x02),
        cmos(0x04),
        cmos(0x07),
        cmos(0x08),
        cmos(0x09),
        cmos(0x0b),
    ];
    decode(raw)
}

/// CMOS registers [second, minute, hour, day, month, year, status B] to
/// seconds since 1970 (BCD or binary, 12 or 24 hour, as status B says).
fn decode(raw: [u8; 7]) -> u64 {
    let mut second = raw[0] as i64;
    let mut minute = raw[1] as i64;
    let mut hour = raw[2] as i64;
    let mut day = raw[3] as i64;
    let mut month = raw[4] as i64;
    let mut year = raw[5] as i64;
    let status_b = raw[6];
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

/// Accepts the wall clock from a driver holding the system-clock right: the
/// raw CMOS registers packed one byte each (second, minute, hour, day, month,
/// year, status B from the bottom). The driver does the port I/O; the kernel
/// validates and converts. Plausible dates only; first writer wins.
pub fn set_from_driver(packed: u64, driver_id: u64) -> bool {
    let raw: [u8; 7] = core::array::from_fn(|i| (packed >> (8 * i)) as u8);
    let bcd = raw[6] & 0x04 == 0;
    let field = |v: u8| {
        if bcd {
            (v & 0x0f) as u32 + (v >> 4) as u32 * 10
        } else {
            v as u32
        }
    };
    let (second, minute, day, month) = (field(raw[0]), field(raw[1]), field(raw[3]), field(raw[4]));
    if second > 59 || minute > 59 || !(1..=31).contains(&day) || !(1..=12).contains(&month) {
        crate::serial_log!(
            "rtc: driver {} sent implausible registers {:#x}; ignored",
            driver_id,
            packed
        );
        return false;
    }
    let seconds = decode(raw);
    const YEAR_2000: u64 = 946_684_800;
    const YEAR_2200: u64 = 7_258_118_400;
    if !(YEAR_2000..YEAR_2200).contains(&seconds) {
        crate::serial_log!(
            "rtc: driver {} offered an implausible time {}; ignored",
            driver_id,
            seconds
        );
        return false;
    }
    if BOOT_UNIX.load(Ordering::Acquire) != 0 {
        return false;
    }
    BOOT_US.store(crate::sleep::now_us(), Ordering::Release);
    BOOT_UNIX.store(seconds, Ordering::Release);
    crate::serial_log!(
        "rtc: wall clock set by driver {} ({} s since 1970)",
        driver_id,
        seconds
    );
    true
}

/// Seconds since the Unix epoch (UTC).
pub fn unix_seconds() -> u64 {
    if BOOT_UNIX.load(Ordering::Acquire) == 0 {
        let now = unsafe { read_once() };
        BOOT_US.store(crate::sleep::now_us(), Ordering::Release);
        BOOT_UNIX.store(now.max(1), Ordering::Release);
        crate::serial_log!("rtc: no clock driver answered; read the CMOS in the kernel");
    }
    BOOT_UNIX.load(Ordering::Acquire)
        + (crate::sleep::now_us() - BOOT_US.load(Ordering::Acquire)) / 1_000_000
}

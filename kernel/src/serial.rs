// src/serial.rs — COM1 (0x3F8) debug output for headless / -ai runs

use core::fmt::{self, Write};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

const COM1: u16 = 0x3F8;

/// Serializes complete log lines across CPUs while preserving each core's IRQ state.
pub static SERIAL_LOCK: crate::sync::IrqSafeSpinlock<()> = crate::sync::IrqSafeSpinlock::new(());

/// Lines waiting for the port. A serial port moves ~11 bytes a millisecond, and
/// each access is a trip to the hypervisor in a VM: a program must not wait for
/// that to be started. Once CPUs have idle loops, those empty this.
struct Backlog {
    bytes: [u8; BACKLOG],
    head: usize,
    tail: usize,
}
const BACKLOG: usize = 64 * 1024;
static QUEUE: crate::sync::IrqSafeSpinlock<Backlog> = crate::sync::IrqSafeSpinlock::new(Backlog {
    bytes: [0; BACKLOG],
    head: 0,
    tail: 0,
});
static PORT: crate::sync::IrqSafeSpinlock<()> = crate::sync::IrqSafeSpinlock::new(());
static DEFERRED: AtomicBool = AtomicBool::new(false);
static WAITING: AtomicUsize = AtomicUsize::new(0);

pub fn defer() {
    DEFERRED.store(true, Ordering::Release);
}

/// Writes out up to `limit` queued bytes. `false`: nothing left to do here.
pub fn drain(limit: usize) -> bool {
    if WAITING.load(Ordering::Acquire) == 0 {
        return false;
    }
    let Some(_port) = PORT.try_lock() else {
        return false;
    };
    let mut sent = 0;
    while sent < limit {
        let mut burst = [0u8; 16];
        let mut count = 0;
        {
            let mut queue = QUEUE.lock();
            while count < burst.len() && queue.head != queue.tail {
                burst[count] = queue.bytes[queue.head % BACKLOG];
                queue.head += 1;
                count += 1;
            }
        }
        if count == 0 {
            break;
        }
        WAITING.fetch_sub(count, Ordering::AcqRel);
        unsafe { port_write(&burst[..count]) };
        sent += count;
    }
    sent != 0
}

/// Everything out now, and no more queueing: the machine is stopping.
pub fn finish() {
    DEFERRED.store(false, Ordering::Release);
    while drain(BACKLOG) {}
}

pub unsafe fn write_bytes(data: &[u8]) {
    if !DEFERRED.load(Ordering::Acquire) {
        return port_write(data);
    }
    let mut rest = data;
    while !rest.is_empty() {
        let mut queue = QUEUE.lock();
        let room = BACKLOG - (queue.tail - queue.head);
        let count = room.min(rest.len());
        for byte in &rest[..count] {
            let at = queue.tail % BACKLOG;
            queue.bytes[at] = *byte;
            queue.tail += 1;
        }
        WAITING.fetch_add(count, Ordering::AcqRel);
        drop(queue);
        rest = &rest[count..];
        // Full: the log is worth more than the time.
        if !rest.is_empty() {
            drain(256);
        }
    }
}

/// Write raw bytes to COM1.
unsafe fn port_write(data: &[u8]) {
    // A burst fits the 16550's FIFO. Waiting for it to drain keeps every byte
    // on real hardware, and in a VM a burst is one exit instead of sixteen.
    #[cfg(target_arch = "x86_64")]
    for burst in data.chunks(16) {
        for _ in 0..100_000 {
            let status: u8;
            core::arch::asm!("in al, dx", in("dx") COM1 + 5, out("al") status, options(nomem, nostack, preserves_flags));
            if status & 0x20 != 0 {
                break;
            }
        }
        core::arch::asm!(
            "rep outsb",
            in("dx") COM1,
            inout("rsi") burst.as_ptr() => _,
            inout("rcx") burst.len() => _,
            options(readonly, nostack, preserves_flags)
        );
    }
    #[cfg(not(target_arch = "x86_64"))]
    let _ = data;
}

/// Write a string to COM1.
pub unsafe fn write_str(s: &str) {
    write_bytes(s.as_bytes());
}

/// `Write` adapter used by `serial_print!`.
pub struct SerialWriter;

impl Write for SerialWriter {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        unsafe { write_str(s) };
        Ok(())
    }
}

/// Formatted serial output.
#[macro_export]
macro_rules! serial_print {
    ($($arg:tt)*) => {{
        use core::fmt::Write as _;
        let _ = write!($crate::serial::SerialWriter, $($arg)*);
    }};
}

/// Serial line with EMURU prefix for automated log parsing (`x.sh run -headless`).
#[macro_export]
macro_rules! serial_log {
    ($($arg:tt)*) => {{
        let _serial_guard = $crate::serial::SERIAL_LOCK.lock();
        $crate::serial_print!("EMURU: ");
        $crate::serial_print!($($arg)*);
        $crate::serial_print!("\n");
    }};
}

// src/serial.rs — COM1 (0x3F8) debug output for headless / -ai runs

use core::fmt::{self, Write};

const COM1: u16 = 0x3F8;

/// Serializes complete log lines across CPUs while preserving each core's IRQ state.
pub static SERIAL_LOCK: crate::sync::IrqSafeSpinlock<()> = crate::sync::IrqSafeSpinlock::new(());

/// Write raw bytes to COM1.
pub unsafe fn write_bytes(data: &[u8]) {
    #[cfg(target_arch = "x86_64")]
    for &b in data {
        core::arch::asm!(
            "out dx, al",
            in("dx") COM1,
            in("al") b,
            options(nomem, nostack, preserves_flags)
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

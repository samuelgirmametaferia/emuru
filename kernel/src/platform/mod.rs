pub mod acpi;
pub mod rtc;

unsafe fn outb(port: u16, value: u8) {
    core::arch::asm!("out dx, al", in("dx") port, in("al") value, options(nomem, nostack, preserves_flags));
}

unsafe fn outw(port: u16, value: u16) {
    core::arch::asm!("out dx, ax", in("dx") port, in("ax") value, options(nomem, nostack, preserves_flags));
}

/// Reboots (`reboot = true`) or powers off. Reset uses the chipset reset
/// control register (0xCF9) then the 8042. Power-off writes SLP_EN to the PM1a
/// control block of the platforms Emuru boots on (QEMU q35/i440fx, Bochs,
/// VirtualBox); real hardware needs the FADT and the DSDT `_S5` package, which
/// is not done. Returns only if the platform ignored every request.
pub fn power(reboot: bool) {
    crate::serial::finish();
    crate::serial_log!("power: {}", if reboot { "reboot" } else { "power off" });
    unsafe {
        if reboot {
            outb(0xcf9, 0x02);
            outb(0xcf9, 0x06);
            outb(0x64, 0xfe);
        } else {
            outw(0x604, 0x2000);
            outw(0xb004, 0x2000);
            outw(0x4004, 0x3400);
        }
    }
    for _ in 0..1_000_000 {
        core::hint::spin_loop();
    }
}

// interrupts/pic.rs
use core::arch::asm;

const PIC1_COMMAND: u16 = 0x20;
const PIC1_DATA: u16 = 0x21;
const PIC2_COMMAND: u16 = 0xA0;
const PIC2_DATA: u16 = 0xA1;

const ICW1_INIT: u8 = 0x11;
const ICW4_8086: u8 = 0x01;

#[inline(always)]
unsafe fn outb(port: u16, value: u8) {
    asm!("out dx, al", in("dx") port, in("al") value, options(nomem, nostack, preserves_flags));
}

#[inline(always)]
unsafe fn inb(port: u16) -> u8 {
    let value: u8;
    asm!("in al, dx", in("dx") port, out("al") value, options(nomem, nostack, preserves_flags));
    value
}

pub fn init() {
    unsafe {
        let _a1 = inb(PIC1_DATA);
        let _a2 = inb(PIC2_DATA);

        outb(PIC1_COMMAND, ICW1_INIT);
        outb(PIC2_COMMAND, ICW1_INIT);

        outb(PIC1_DATA, 32);
        outb(PIC2_DATA, 40);

        outb(PIC1_DATA, 4);
        outb(PIC2_DATA, 2);

        outb(PIC1_DATA, ICW4_8086);
        outb(PIC2_DATA, ICW4_8086);

        // Mask all IRQs EXCEPT IRQ1 (Keyboard, bit 1) on PIC1 (0xFD = 1111 1101)
        // Mask ALL IRQs on PIC2 (0xFF = 1111 1111)
        outb(PIC1_DATA, 0xFD);
        outb(PIC2_DATA, 0xFF);
    }
}

/// Disable the legacy IRQ1 path after an I/O APIC route has been installed.
/// Keeping both paths live duplicates every make and break scancode.
pub fn mask_keyboard() {
    unsafe {
        outb(PIC1_DATA, inb(PIC1_DATA) | (1 << 1));
    }
}

pub fn end_of_interrupt(irq: u8) {
    unsafe {
        if irq >= 8 {
            outb(PIC2_COMMAND, 0x20);
        }
        outb(PIC1_COMMAND, 0x20);
    }
}

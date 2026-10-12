// src/interrupts/idt.rs

use crate::sync::IrqSafeSpinlock;
use core::mem::size_of;

#[repr(C, packed)]
#[derive(Copy, Clone)]
pub struct IdtEntry {
    offset_low: u16,
    selector: u16,
    ist: u8,
    type_attr: u8,
    offset_mid: u16,
    offset_high: u32,
    zero: u32,
}

impl IdtEntry {
    pub const NULL: Self = Self {
        offset_low: 0,
        selector: 0,
        ist: 0,
        type_attr: 0,
        offset_mid: 0,
        offset_high: 0,
        zero: 0,
    };

    pub fn set_handler(&mut self, handler_addr: u64) {
        self.offset_low = handler_addr as u16;
        self.selector = 0x08; // Kernel Code Segment
        self.ist = 0;
        self.type_attr = 0x8E; // Present, Ring 0, 64-bit Interrupt Gate
        self.offset_mid = (handler_addr >> 16) as u16;
        self.offset_high = (handler_addr >> 32) as u32;
        self.zero = 0;
    }

    pub fn set_handler_with_ist(&mut self, handler_addr: u64, ist_index: u8) {
        self.set_handler(handler_addr);
        self.ist = ist_index; // Dedicated interrupt stack slot
    }
}

#[repr(C, packed)]
struct IdtPointer {
    limit: u16,
    base: u64,
}

static IDT: IrqSafeSpinlock<[IdtEntry; 256]> = IrqSafeSpinlock::new([IdtEntry::NULL; 256]);

/// Initializes and loads the IDT for the current CPU core.
pub fn init() {
    let idt_guard = IDT.lock();
    let idt_ptr = IdtPointer {
        limit: (size_of::<[IdtEntry; 256]>() - 1) as u16,
        base: idt_guard.as_ptr() as u64,
    };

    unsafe {
        core::arch::asm!("lidt [{0}]", in(reg) &idt_ptr, options(readonly, nostack, preserves_flags));
    }
}

/// Sets an interrupt vector handler safely across cores.
pub unsafe fn set_vector(vector: usize, handler: u64, ist: u8) {
    let mut idt_guard = IDT.lock();
    if ist > 0 {
        idt_guard[vector].set_handler_with_ist(handler, ist);
    } else {
        idt_guard[vector].set_handler(handler);
    }
}

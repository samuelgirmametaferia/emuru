//! Minimal MADT-directed I/O APIC routing for legacy device interrupts.

use crate::platform::acpi::LegacyIrqRoute;

unsafe fn write(base: u64, register: u32, value: u32) {
    core::ptr::write_volatile(base as *mut u32, register);
    core::ptr::write_volatile((base + 0x10) as *mut u32, value);
}

unsafe fn read(base: u64, register: u32) -> u32 {
    core::ptr::write_volatile(base as *mut u32, register);
    core::ptr::read_volatile((base + 0x10) as *const u32)
}

pub unsafe fn route(route: LegacyIrqRoute, vector: u8, apic_id: u8) -> bool {
    let Ok(mapped) = crate::memory::vmm::map_mmio(route.ioapic_address, 0x20) else {
        return false;
    };
    let base = mapped as u64;
    let entries = ((read(base, 1) >> 16) & 0xff) + 1;
    let index = route.gsi - route.gsi_base;
    if index >= entries || vector < 32 {
        return false;
    }
    let low_register = 0x10 + index * 2;
    write(base, low_register, 1 << 16); // mask during destination update
    write(base, low_register + 1, (apic_id as u32) << 24);
    let mut low = vector as u32;
    if route.active_low {
        low |= 1 << 13;
    }
    if route.level_triggered {
        low |= 1 << 15;
    }
    write(base, low_register, low);
    true
}

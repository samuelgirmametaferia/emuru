//! Minimal x86 PCI configuration access used during native device bring-up.
//!
//! Configuration mechanism #1 is universally available in the QEMU q35
//! integration target and on conventional x86 PCI hosts. ECAM/MCFG can be
//! added behind the same `PciFunction` API without touching NVMe.

use crate::memory;
use crate::sync::IrqSafeSpinlock;
use alloc::vec::Vec;
use core::arch::asm;
use core::ptr::write_volatile;
use core::sync::atomic::{fence, Ordering};

static CONFIG_LOCK: IrqSafeSpinlock<()> = IrqSafeSpinlock::new(());

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PciAddress {
    pub bus: u8,
    pub device: u8,
    pub function: u8,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PciFunction {
    pub address: PciAddress,
    pub vendor_id: u16,
    pub device_id: u16,
    pub class_code: u8,
    pub subclass: u8,
    pub programming_interface: u8,
    pub revision: u8,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MemoryBar {
    pub physical_address: u64,
    pub size: u64,
    pub prefetchable: bool,
    pub is_64_bit: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IoBar {
    pub base_port: u16,
    pub size: u16,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct PciCapability {
    pub id: u8,
    pub offset: u8,
}

pub struct MsixTable {
    function: PciFunction,
    capability_offset: u8,
    table: *mut u8,
    entries: u16,
    enabled: bool,
}

unsafe impl Send for MsixTable {}

impl MsixTable {
    /// Discovers and maps the standard MSI-X table while leaving the function
    /// masked. BAR and table bounds are checked before any MMIO write.
    pub unsafe fn probe(function: PciFunction) -> Result<Option<Self>, &'static str> {
        let capability = function
            .capabilities()?
            .into_iter()
            .find(|capability| capability.id == 0x11);
        let Some(capability) = capability else {
            return Ok(None);
        };
        let header = function.read_u32(capability.offset);
        let entries = (((header >> 16) & 0x07ff) + 1) as u16;
        let table_info = function.read_u32(capability.offset.wrapping_add(4));
        let bar_index = (table_info & 7) as u8;
        let table_offset = (table_info & !7) as u64;
        let bar = function
            .memory_bar(bar_index)
            .ok_or("pci: invalid MSI-X BAR")?;
        let table_bytes = (entries as u64)
            .checked_mul(16)
            .ok_or("pci: MSI-X table overflow")?;
        if table_offset
            .checked_add(table_bytes)
            .is_none_or(|end| end > bar.size)
        {
            return Err("pci: MSI-X table outside BAR");
        }
        let table =
            memory::vmm::map_mmio(bar.physical_address + table_offset, table_bytes as usize)
                .map_err(|_| "pci: MSI-X table mapping failed")?;
        let result = Self {
            function,
            capability_offset: capability.offset,
            table,
            entries,
            enabled: false,
        };
        result.set_control(false, true);
        for entry in 0..entries {
            write_volatile(result.table.add(entry as usize * 16 + 12) as *mut u32, 1);
        }
        Ok(Some(result))
    }

    pub const fn entries(&self) -> u16 {
        self.entries
    }

    /// Programs one fixed-delivery MSI message and unmasks only that entry.
    pub unsafe fn program(
        &mut self,
        entry: u16,
        interrupt_vector: u8,
        destination_apic_id: u8,
    ) -> Result<(), &'static str> {
        if entry >= self.entries || !(32..=254).contains(&interrupt_vector) {
            return Err("pci: invalid MSI-X vector");
        }
        let pointer = self.table.add(entry as usize * 16);
        write_volatile(pointer.add(12) as *mut u32, 1);
        write_volatile(
            pointer as *mut u32,
            0xfee0_0000u32 | ((destination_apic_id as u32) << 12),
        );
        write_volatile(pointer.add(4) as *mut u32, 0);
        write_volatile(pointer.add(8) as *mut u32, interrupt_vector as u32);
        fence(Ordering::SeqCst);
        write_volatile(pointer.add(12) as *mut u32, 0);
        Ok(())
    }

    pub fn enable(&mut self) {
        self.set_control(true, false);
        self.enabled = true;
    }

    fn set_control(&self, enabled: bool, function_masked: bool) {
        let mut header = self.function.read_u32(self.capability_offset);
        header &= !((1 << 31) | (1 << 30));
        if enabled {
            header |= 1 << 31;
        }
        if function_masked {
            header |= 1 << 30;
        }
        self.function.write_u32(self.capability_offset, header);
    }
}

impl Drop for MsixTable {
    fn drop(&mut self) {
        if self.enabled {
            self.set_control(false, true);
        }
    }
}

impl PciFunction {
    pub fn read_u32(self, offset: u8) -> u32 {
        let _guard = CONFIG_LOCK.lock();
        unsafe { config_read_unlocked(self.address, offset) }
    }

    pub fn write_u32(self, offset: u8, value: u32) {
        let _guard = CONFIG_LOCK.lock();
        unsafe { config_write_unlocked(self.address, offset, value) }
    }

    pub fn read_u8(self, offset: u8) -> u8 {
        let value = self.read_u32(offset & 0xfc);
        (value >> ((offset & 3) * 8)) as u8
    }

    pub fn read_u16(self, offset: u8) -> u16 {
        let value = self.read_u32(offset & 0xfc);
        (value >> ((offset & 2) * 8)) as u16
    }

    pub const fn requester_id(self) -> u32 {
        ((self.address.bus as u32) << 8)
            | ((self.address.device as u32) << 3)
            | self.address.function as u32
    }

    /// Walks the conventional PCI capability list with cycle, alignment, and
    /// bounds checks. Extended PCIe capabilities will be supplied by the ECAM
    /// backend; virtio's vendor capabilities live in this standard list.
    pub fn capabilities(self) -> Result<Vec<PciCapability>, &'static str> {
        let command_status = self.read_u32(0x04);
        if command_status & (1 << 20) == 0 {
            return Ok(Vec::new());
        }
        let mut result = Vec::new();
        result
            .try_reserve(16)
            .map_err(|_| "pci: capability allocation failed")?;
        let mut visited = [false; 256];
        let mut offset = self.read_u8(0x34) & !3;
        while offset != 0 {
            if !(0x40..=0xfc).contains(&offset) || visited[offset as usize] {
                return Err("pci: malformed capability list");
            }
            visited[offset as usize] = true;
            let header = self.read_u32(offset);
            result.push(PciCapability {
                id: header as u8,
                offset,
            });
            if result.len() > 48 {
                return Err("pci: excessive capability list");
            }
            offset = ((header >> 8) as u8) & !3;
        }
        Ok(result)
    }

    pub fn enable_memory_and_bus_mastering(self) {
        let _guard = CONFIG_LOCK.lock();
        unsafe {
            let value = config_read_unlocked(self.address, 0x04);
            // Memory-space decode + bus mastering, with legacy INTx disabled;
            // the initial NVMe path polls completion queues.
            config_write_unlocked(self.address, 0x04, value | (1 << 1) | (1 << 2) | (1 << 10));
        }
    }

    pub fn enable_memory_space(self) {
        let _guard = CONFIG_LOCK.lock();
        unsafe {
            let value = config_read_unlocked(self.address, 0x04);
            config_write_unlocked(self.address, 0x04, value | (1 << 1));
        }
    }

    pub fn enable_io_and_memory_space(self) {
        let _guard = CONFIG_LOCK.lock();
        unsafe {
            let value = config_read_unlocked(self.address, 0x04);
            config_write_unlocked(self.address, 0x04, value | (1 << 0) | (1 << 1));
        }
    }

    /// Resolves a conventional PCI I/O BAR without trusting firmware-reported
    /// lengths. Emuru currently targets the x86 16-bit port address space and
    /// rejects BARs that cannot be represented by `in`/`out` through DX.
    pub fn io_bar(self, index: u8) -> Option<IoBar> {
        if index >= 6 {
            return None;
        }
        let _guard = CONFIG_LOCK.lock();
        unsafe {
            let offset = 0x10 + index * 4;
            let command = config_read_unlocked(self.address, 0x04);
            config_write_unlocked(self.address, 0x04, command & !(1 << 0));
            let original = config_read_unlocked(self.address, offset);
            if original & 1 == 0 {
                config_write_unlocked(self.address, 0x04, command);
                return None;
            }
            config_write_unlocked(self.address, offset, 0xffff_ffff);
            let mask = config_read_unlocked(self.address, offset);
            config_write_unlocked(self.address, offset, original);
            config_write_unlocked(self.address, 0x04, command);

            let address = original & 0xffff_fffc;
            let address_mask = mask & 0xffff_fffc;
            let size = (!address_mask).wrapping_add(1);
            if address == 0
                || address > u16::MAX as u32
                || size == 0
                || size > u16::MAX as u32
                || !size.is_power_of_two()
            {
                return None;
            }
            Some(IoBar {
                base_port: address as u16,
                size: size as u16,
            })
        }
    }

    pub fn memory_bar(self, index: u8) -> Option<MemoryBar> {
        if index >= 6 {
            return None;
        }
        let _guard = CONFIG_LOCK.lock();
        unsafe {
            let offset = 0x10 + index * 4;
            let command = config_read_unlocked(self.address, 0x04);
            config_write_unlocked(self.address, 0x04, command & !(1 << 1));
            let original_low = config_read_unlocked(self.address, offset);
            if original_low & 1 != 0 {
                config_write_unlocked(self.address, 0x04, command);
                return None;
            }
            let kind = (original_low >> 1) & 3;
            let is_64_bit = kind == 2;
            if (kind != 0 && !is_64_bit) || (is_64_bit && index == 5) {
                config_write_unlocked(self.address, 0x04, command);
                return None;
            }
            let original_high = if is_64_bit {
                config_read_unlocked(self.address, offset + 4)
            } else {
                0
            };
            config_write_unlocked(self.address, offset, 0xffff_ffff);
            if is_64_bit {
                config_write_unlocked(self.address, offset + 4, 0xffff_ffff);
            }
            let mask_low = config_read_unlocked(self.address, offset);
            let mask_high = if is_64_bit {
                config_read_unlocked(self.address, offset + 4)
            } else {
                0
            };
            config_write_unlocked(self.address, offset, original_low);
            if is_64_bit {
                config_write_unlocked(self.address, offset + 4, original_high);
            }
            config_write_unlocked(self.address, 0x04, command);

            let address = ((original_high as u64) << 32) | (original_low as u64 & !0xf);
            let mask = if is_64_bit {
                ((mask_high as u64) << 32) | (mask_low as u64 & !0xf)
            } else {
                mask_low as u64 & 0xffff_fff0
            };
            let size = (!mask).wrapping_add(1) & if is_64_bit { u64::MAX } else { 0xffff_ffff };
            if address == 0 || size == 0 || !size.is_power_of_two() {
                return None;
            }
            Some(MemoryBar {
                physical_address: address,
                size,
                prefetchable: original_low & (1 << 3) != 0,
                is_64_bit,
            })
        }
    }
}

pub fn find_class(class_code: u8, subclass: u8, programming_interface: u8) -> Option<PciFunction> {
    find_function(|found| {
        found.class_code == class_code
            && found.subclass == subclass
            && found.programming_interface == programming_interface
    })
}

pub fn find_vendor_device(vendor_id: u16, device_id: u16) -> Option<PciFunction> {
    find_function(|found| found.vendor_id == vendor_id && found.device_id == device_id)
}

fn find_function(mut matches: impl FnMut(PciFunction) -> bool) -> Option<PciFunction> {
    let _guard = CONFIG_LOCK.lock();
    for bus in 0u16..=255 {
        for device in 0u8..32 {
            let first_address = PciAddress {
                bus: bus as u8,
                device,
                function: 0,
            };
            let vendor_device = unsafe { config_read_unlocked(first_address, 0) };
            if vendor_device as u16 == 0xffff {
                continue;
            }
            let header = unsafe { config_read_unlocked(first_address, 0x0c) };
            let function_count = if header & (1 << 23) != 0 { 8 } else { 1 };
            for function in 0..function_count {
                let address = PciAddress {
                    bus: bus as u8,
                    device,
                    function,
                };
                let vendor_device = unsafe { config_read_unlocked(address, 0) };
                if vendor_device as u16 == 0xffff {
                    continue;
                }
                let class = unsafe { config_read_unlocked(address, 0x08) };
                let found = PciFunction {
                    address,
                    vendor_id: vendor_device as u16,
                    device_id: (vendor_device >> 16) as u16,
                    class_code: (class >> 24) as u8,
                    subclass: (class >> 16) as u8,
                    programming_interface: (class >> 8) as u8,
                    revision: class as u8,
                };
                if matches(found) {
                    return Some(found);
                }
            }
        }
    }
    None
}

unsafe fn config_read_unlocked(address: PciAddress, offset: u8) -> u32 {
    let selector = 1u32 << 31
        | (address.bus as u32) << 16
        | (address.device as u32) << 11
        | (address.function as u32) << 8
        | (offset as u32 & 0xfc);
    asm!("out dx, eax", in("dx") 0xcf8u16, in("eax") selector, options(nostack, preserves_flags));
    let value: u32;
    asm!("in eax, dx", in("dx") 0xcfcu16, out("eax") value, options(nostack, preserves_flags));
    value
}

unsafe fn config_write_unlocked(address: PciAddress, offset: u8, value: u32) {
    let selector = 1u32 << 31
        | (address.bus as u32) << 16
        | (address.device as u32) << 11
        | (address.function as u32) << 8
        | (offset as u32 & 0xfc);
    asm!("out dx, eax", in("dx") 0xcf8u16, in("eax") selector, options(nostack, preserves_flags));
    asm!("out dx, eax", in("dx") 0xcfcu16, in("eax") value, options(nostack, preserves_flags));
}

/// Every function on the bus (hardware inventory).
pub fn enumerate() -> alloc::vec::Vec<PciFunction> {
    let mut found = alloc::vec::Vec::new();
    find_function(|function| {
        found.push(function);
        false
    });
    found
}

/// Every function with the given vendor/device pair (e.g. several virtio-input
/// devices).
pub fn find_all_vendor_device(vendor_id: u16, device_id: u16) -> alloc::vec::Vec<PciFunction> {
    let mut found = alloc::vec::Vec::new();
    find_function(|function| {
        if function.vendor_id == vendor_id && function.device_id == device_id {
            found.push(function);
        }
        false
    });
    found
}

//! Minimal, allocation-free ACPI CPU-topology discovery.
//!
//! Only the RSDP, XSDT/RSDT, MADT header, Local APIC and x2APIC records are
//! consumed here. Other platform policy belongs in separate parsers.

use crate::scheduler::percpu::MAX_CPUS;

#[derive(Clone, Copy)]
pub struct CpuTopology {
    pub apic_ids: [u32; MAX_CPUS],
    pub len: usize,
    pub from_madt: bool,
}

#[derive(Clone, Copy)]
pub struct LegacyIrqRoute {
    pub ioapic_address: u64,
    pub gsi_base: u32,
    pub gsi: u32,
    pub active_low: bool,
    pub level_triggered: bool,
}

impl CpuTopology {
    pub const fn empty() -> Self {
        Self {
            apic_ids: [0; MAX_CPUS],
            len: 0,
            from_madt: false,
        }
    }

    fn push(&mut self, apic_id: u32) {
        if self.len < self.apic_ids.len() && !self.apic_ids[..self.len].contains(&apic_id) {
            self.apic_ids[self.len] = apic_id;
            self.len += 1;
        }
    }

    pub fn legacy_contiguous(count: usize) -> Self {
        let mut topology = Self::empty();
        for id in 0..core::cmp::min(count, MAX_CPUS) {
            topology.push(id as u32);
        }
        topology
    }
}

unsafe fn bytes_at<'a>(hhdm: u64, physical: u64, length: usize) -> &'a [u8] {
    core::slice::from_raw_parts((hhdm + physical) as *const u8, length)
}

fn checksum(bytes: &[u8]) -> bool {
    bytes.iter().fold(0u8, |sum, byte| sum.wrapping_add(*byte)) == 0
}

fn u32_at(bytes: &[u8], offset: usize) -> Option<u32> {
    Some(u32::from_le_bytes(
        bytes.get(offset..offset + 4)?.try_into().ok()?,
    ))
}

fn u64_at(bytes: &[u8], offset: usize) -> Option<u64> {
    Some(u64::from_le_bytes(
        bytes.get(offset..offset + 8)?.try_into().ok()?,
    ))
}

unsafe fn sdt(hhdm: u64, physical: u64) -> Option<&'static [u8]> {
    let header = bytes_at(hhdm, physical, 36);
    let length = u32_at(header, 4)? as usize;
    if !(36..=1024 * 1024).contains(&length) {
        return None;
    }
    let table = bytes_at(hhdm, physical, length);
    checksum(table).then_some(table)
}

unsafe fn parse_madt(hhdm: u64, physical: u64, topology: &mut CpuTopology) -> bool {
    let Some(table) = sdt(hhdm, physical) else {
        return false;
    };
    if table.get(0..4) != Some(b"APIC") || table.len() < 44 {
        return false;
    }
    let mut offset = 44usize;
    while offset + 2 <= table.len() {
        let kind = table[offset];
        let length = table[offset + 1] as usize;
        if length < 2 || offset + length > table.len() {
            return false;
        }
        match kind {
            0 if length >= 8 => {
                let flags = u32_at(table, offset + 4).unwrap_or(0);
                if flags & 3 != 0 {
                    topology.push(table[offset + 3] as u32);
                }
            }
            9 if length >= 16 => {
                let apic_id = u32_at(table, offset + 4).unwrap_or(u32::MAX);
                let flags = u32_at(table, offset + 8).unwrap_or(0);
                if flags & 3 != 0 && apic_id != u32::MAX {
                    topology.push(apic_id);
                }
            }
            _ => {}
        }
        offset += length;
    }
    topology.from_madt = topology.len != 0;
    topology.from_madt
}

unsafe fn find_madt(rsdp_physical: u64, hhdm: u64) -> Option<&'static [u8]> {
    if rsdp_physical == 0 {
        return None;
    }
    let rsdp20 = bytes_at(hhdm, rsdp_physical, 36);
    if rsdp20.get(0..8) != Some(b"RSD PTR ") || !checksum(&rsdp20[..20]) {
        return None;
    }
    let revision = rsdp20[15];
    let (root, entry_size) =
        if revision >= 2 && u32_at(rsdp20, 20).is_some_and(|n| n >= 36) && checksum(rsdp20) {
            (u64_at(rsdp20, 24)?, 8usize)
        } else {
            (u32_at(rsdp20, 16)? as u64, 4usize)
        };
    let root_table = sdt(hhdm, root)?;
    let mut offset = 36usize;
    while offset + entry_size <= root_table.len() {
        let address = if entry_size == 8 {
            u64_at(root_table, offset)?
        } else {
            u32_at(root_table, offset)? as u64
        };
        if let Some(table) = sdt(hhdm, address) {
            if table.get(0..4) == Some(b"APIC") && table.len() >= 44 {
                return Some(table);
            }
        }
        offset += entry_size;
    }
    None
}

/// Resolve the MADT route for a legacy ISA IRQ. This includes interrupt-source
/// overrides used by real PCs as well as Q35/UTM's I/O APIC topology.
pub unsafe fn legacy_irq_route(rsdp_physical: u64, hhdm: u64, irq: u8) -> Option<LegacyIrqRoute> {
    let table = find_madt(rsdp_physical, hhdm)?;
    let mut ioapic_address = 0u64;
    let mut gsi_base = 0u32;
    let mut gsi = irq as u32;
    let mut flags = 0u16;
    let mut offset = 44usize;
    while offset + 2 <= table.len() {
        let kind = table[offset];
        let length = table[offset + 1] as usize;
        if length < 2 || offset + length > table.len() {
            return None;
        }
        if kind == 1 && length >= 12 && ioapic_address == 0 {
            ioapic_address = u32_at(table, offset + 4)? as u64;
            gsi_base = u32_at(table, offset + 8)?;
        } else if kind == 2 && length >= 10 && table[offset + 2] == 0 && table[offset + 3] == irq {
            gsi = u32_at(table, offset + 4)?;
            flags = u16::from_le_bytes(table.get(offset + 8..offset + 10)?.try_into().ok()?);
        }
        offset += length;
    }
    if ioapic_address == 0 || gsi < gsi_base {
        return None;
    }
    Some(LegacyIrqRoute {
        ioapic_address,
        gsi_base,
        gsi,
        active_low: flags & 0b11 == 0b11,
        level_triggered: (flags >> 2) & 0b11 == 0b11,
    })
}

/// Enumerates enabled CPUs from MADT. A bounded CPUID fallback keeps older
/// virtual-machine firmware bootable, but is deliberately marked in telemetry.
pub unsafe fn cpu_topology(rsdp_physical: u64, hhdm: u64) -> CpuTopology {
    let mut topology = CpuTopology::empty();
    if rsdp_physical != 0 {
        let rsdp20 = bytes_at(hhdm, rsdp_physical, 36);
        if rsdp20.get(0..8) == Some(b"RSD PTR ") && checksum(&rsdp20[..20]) {
            let revision = rsdp20[15];
            let (root, entry_size) =
                if revision >= 2 && u32_at(rsdp20, 20).is_some_and(|n| n >= 36) && checksum(rsdp20)
                {
                    (u64_at(rsdp20, 24).unwrap_or(0), 8usize)
                } else {
                    (u32_at(rsdp20, 16).unwrap_or(0) as u64, 4usize)
                };
            if let Some(root_table) = sdt(hhdm, root) {
                let mut offset = 36usize;
                while offset + entry_size <= root_table.len() {
                    let address = if entry_size == 8 {
                        u64_at(root_table, offset).unwrap_or(0)
                    } else {
                        u32_at(root_table, offset).unwrap_or(0) as u64
                    };
                    if address != 0 && parse_madt(hhdm, address, &mut topology) {
                        break;
                    }
                    offset += entry_size;
                }
            }
        }
    }
    if topology.len == 0 {
        let cpuid = core::arch::x86_64::__cpuid(1);
        let count = core::cmp::max(1, ((cpuid.ebx >> 16) & 0xff) as usize);
        for id in 0..core::cmp::min(count, MAX_CPUS) {
            topology.push(id as u32);
        }
    }
    crate::serial_log!(
        "ACPI: CPU topology source={} count={}",
        if topology.from_madt {
            "MADT"
        } else {
            "CPUID fallback"
        },
        topology.len
    );
    topology
}

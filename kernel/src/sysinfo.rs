//! System information for userspace tools (task manager, `ps`, `free`).

use crate::sync::Spinlock;
use crate::usr::{self, ERR_INVALID};
use alloc::collections::BTreeMap;
use alloc::vec::Vec;

pub const INFO_SYSTEM: u64 = 0;
pub const INFO_PROCESSES: u64 = 1;
pub const INFO_LOG: u64 = 2;
pub const INFO_PCI: u64 = 3;
pub const INFO_CPU: u64 = 4;
pub const INFO_TRACE: u64 = 5;
pub const INFO_STORAGE: u64 = 6;
/// Random bytes, at most 256 a call.
pub const INFO_RANDOM: u64 = 7;

/// ObjectFS volume statistics (`df`).
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct StorageInfo {
    pub block_size: u64,
    pub total_blocks: u64,
    pub free_blocks: u64,
    pub objects: u64,
    pub transactions: u64,
    pub journal_used: u64,
    pub journal_total: u64,
    pub checkpoints: u64,
    pub fragmentation_bp: u32,
    pub journal_bank: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SystemInfo {
    pub uptime_us: u64,
    pub memory_total: u64,
    pub memory_free: u64,
    pub cpus: u32,
    pub processes: u32,
    pub gpu_backend: u32,
    pub reserved: u32,
    pub gpu_frames: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ProcessInfo {
    pub pid: u64,
    pub parent: u64,
    pub started_us: u64,
    pub state: u32,
    /// Authority held now, from the live capability table (SPAWN_* bits).
    pub held: u32,
    pub name: [u8; 48],
    /// CPU time used so far, all threads (scheduler accounting).
    pub cpu_us: u64,
}

/// One PCI function (16 bytes).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct PciInfo {
    pub bus: u8,
    pub device: u8,
    pub function: u8,
    pub class_code: u8,
    pub subclass: u8,
    pub programming_interface: u8,
    pub revision: u8,
    pub reserved: u8,
    pub vendor_id: u16,
    pub device_id: u16,
    pub reserved2: u32,
}

/// Boot CPU identity and clocks.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct CpuInfo {
    pub brand: [u8; 48],
    pub vendor: [u8; 16],
    pub family: u32,
    pub model: u32,
    pub stepping: u32,
    pub features: u32,
    pub tsc_mhz: u32,
    pub cores: u32,
}

struct Entry {
    parent: u64,
    started_us: u64,
    alive: bool,
    name: [u8; 48],
}

static PROCESSES: Spinlock<BTreeMap<u64, Entry>> = Spinlock::new(BTreeMap::new());

pub fn note_spawn(pid: u64, parent: u64, name: &str) {
    let mut entry = Entry {
        parent,
        started_us: crate::sleep::now_us(),
        alive: true,
        name: [0; 48],
    };
    let bytes = name.as_bytes();
    let count = bytes.len().min(47);
    entry.name[..count].copy_from_slice(&bytes[..count]);
    PROCESSES.lock().insert(pid, entry);
}

pub fn note_exit(pid: u64) {
    let mut processes = PROCESSES.lock();
    processes.remove(&pid);
}

pub fn syscall(operation: u64, _argument: u64, address: u64, length: u64) -> u64 {
    // The log and the device list describe other people's activity and the
    // machine; an agent was not granted either.
    if !matches!(operation, INFO_SYSTEM | INFO_CPU | INFO_RANDOM)
        && crate::process::current_agent().is_some()
    {
        return usr::ERR_PERM;
    }
    match operation {
        INFO_RANDOM => {
            let mut bytes = [0u8; 256];
            let count = (length as usize).min(bytes.len());
            for chunk in bytes[..count].chunks_mut(8) {
                let value = crate::random::u64().to_le_bytes();
                chunk.copy_from_slice(&value[..chunk.len()]);
            }
            match usr::copy_out(address, &bytes[..count]) {
                Ok(()) => count as u64,
                Err(error) => error,
            }
        }
        INFO_SYSTEM => {
            let pmm = crate::memory::pmm::stats();
            let info = SystemInfo {
                uptime_us: crate::sleep::now_us(),
                memory_total: pmm.total_frames * 4096,
                memory_free: pmm.free_frames * 4096,
                cpus: crate::rayleigh::soft::worker_count() as u32,
                processes: PROCESSES.lock().values().filter(|e| e.alive).count() as u32,
                gpu_backend: crate::rayleigh::backend(),
                reserved: 0,
                gpu_frames: crate::rayleigh::presented_frames(),
            };
            match usr::write_struct(address, &info) {
                Ok(()) => 0,
                Err(error) => error,
            }
        }
        INFO_PROCESSES => {
            let capacity = length as usize / core::mem::size_of::<ProcessInfo>();
            let list: Vec<ProcessInfo> = PROCESSES
                .lock()
                .iter()
                .filter(|(_, entry)| entry.alive)
                .take(capacity)
                .map(|(pid, entry)| ProcessInfo {
                    pid: *pid,
                    parent: entry.parent,
                    started_us: entry.started_us,
                    state: 0,
                    held: 0,
                    name: entry.name,
                    cpu_us: 0,
                })
                .collect();
            // Filled after the registry lock is released: the lookup takes
            // the process arena's own lock.
            let mut list = list;
            for info in list.iter_mut() {
                info.cpu_us = crate::process::cpu_time_us(info.pid);
                info.held = crate::process::held_authority(info.pid);
            }
            let bytes = unsafe {
                core::slice::from_raw_parts(
                    list.as_ptr() as *const u8,
                    list.len() * core::mem::size_of::<ProcessInfo>(),
                )
            };
            match usr::copy_out(address, bytes) {
                Ok(()) => list.len() as u64,
                Err(error) => error,
            }
        }
        INFO_LOG => {
            // Diagnostic log line from userspace to the serial console.
            let length = (length as usize).min(240);
            match usr::copy_in(address, length) {
                Ok(bytes) => {
                    let pid = usr::caller().map(|c| c.pid).unwrap_or(0);
                    let text = core::str::from_utf8(&bytes).unwrap_or("<invalid utf-8>");
                    crate::serial_log!("[pid {}] {}", pid, text.trim_end());
                    0
                }
                Err(error) => error,
            }
        }
        INFO_PCI => {
            let capacity = length as usize / core::mem::size_of::<PciInfo>();
            let list: Vec<PciInfo> = crate::driver::pci::enumerate()
                .into_iter()
                .take(capacity)
                .map(|f| PciInfo {
                    bus: f.address.bus,
                    device: f.address.device,
                    function: f.address.function,
                    class_code: f.class_code,
                    subclass: f.subclass,
                    programming_interface: f.programming_interface,
                    revision: f.revision,
                    reserved: 0,
                    vendor_id: f.vendor_id,
                    device_id: f.device_id,
                    reserved2: 0,
                })
                .collect();
            let bytes = unsafe {
                core::slice::from_raw_parts(
                    list.as_ptr() as *const u8,
                    list.len() * core::mem::size_of::<PciInfo>(),
                )
            };
            match usr::copy_out(address, bytes) {
                Ok(()) => list.len() as u64,
                Err(error) => error,
            }
        }
        INFO_CPU => {
            use core::arch::x86_64::__cpuid;
            let mut info = CpuInfo {
                brand: [0; 48],
                vendor: [0; 16],
                family: 0,
                model: 0,
                stepping: 0,
                features: 0,
                tsc_mhz: crate::scheduler::cycles_per_us() as u32,
                cores: crate::rayleigh::soft::worker_count() as u32,
            };
            unsafe {
                let leaf0 = __cpuid(0);
                info.vendor[0..4].copy_from_slice(&leaf0.ebx.to_le_bytes());
                info.vendor[4..8].copy_from_slice(&leaf0.edx.to_le_bytes());
                info.vendor[8..12].copy_from_slice(&leaf0.ecx.to_le_bytes());
                let leaf1 = __cpuid(1);
                let base_family = (leaf1.eax >> 8) & 0xf;
                let base_model = (leaf1.eax >> 4) & 0xf;
                info.stepping = leaf1.eax & 0xf;
                info.family = if base_family == 0xf {
                    base_family + ((leaf1.eax >> 20) & 0xff)
                } else {
                    base_family
                };
                info.model = if base_family == 0x6 || base_family == 0xf {
                    base_model | (((leaf1.eax >> 16) & 0xf) << 4)
                } else {
                    base_model
                };
                // bit0 sse4.2, bit1 avx, bit2 aes, bit3 popcnt, bit4 x2apic, bit5 rdrand
                let mut features = 0u32;
                if leaf1.ecx & (1 << 20) != 0 {
                    features |= 1;
                }
                if leaf1.ecx & (1 << 28) != 0 {
                    features |= 2;
                }
                if leaf1.ecx & (1 << 25) != 0 {
                    features |= 4;
                }
                if leaf1.ecx & (1 << 23) != 0 {
                    features |= 8;
                }
                if leaf1.ecx & (1 << 21) != 0 {
                    features |= 16;
                }
                if leaf1.ecx & (1 << 30) != 0 {
                    features |= 32;
                }
                let max_ext = __cpuid(0x8000_0000).eax;
                if leaf0.eax >= 7 && __cpuid(7).ebx & (1 << 5) != 0 {
                    features |= 64;
                } // avx2
                info.features = features;
                if max_ext >= 0x8000_0004 {
                    for (index, leaf) in (0x8000_0002u32..=0x8000_0004).enumerate() {
                        let r = __cpuid(leaf);
                        let base = index * 16;
                        info.brand[base..base + 4].copy_from_slice(&r.eax.to_le_bytes());
                        info.brand[base + 4..base + 8].copy_from_slice(&r.ebx.to_le_bytes());
                        info.brand[base + 8..base + 12].copy_from_slice(&r.ecx.to_le_bytes());
                        info.brand[base + 12..base + 16].copy_from_slice(&r.edx.to_le_bytes());
                    }
                    info.brand[47] = 0;
                }
            }
            match usr::write_struct(address, &info) {
                Ok(()) => 0,
                Err(error) => error,
            }
        }
        INFO_TRACE => {
            // Newest records of one CPU's ring (argument = cpu), 32 bytes each.
            let capacity =
                (length as usize / core::mem::size_of::<crate::trace::Record>()).min(512);
            let mut records = alloc::vec![crate::trace::Record::default(); capacity];
            let written = crate::trace::snapshot(_argument as usize, &mut records);
            let bytes = unsafe {
                core::slice::from_raw_parts(
                    records.as_ptr() as *const u8,
                    written * core::mem::size_of::<crate::trace::Record>(),
                )
            };
            match usr::copy_out(address, bytes) {
                Ok(()) => written as u64,
                Err(error) => error,
            }
        }
        INFO_STORAGE => {
            let Some((stats, block_size)) = crate::storage::runtime::stats() else {
                return ERR_INVALID;
            };
            let info = StorageInfo {
                block_size: block_size as u64,
                total_blocks: stats.total_blocks,
                free_blocks: stats.free_blocks,
                objects: stats.object_count,
                transactions: stats.transaction,
                journal_used: stats.log_blocks_used,
                journal_total: stats.log_blocks_total,
                checkpoints: stats.checkpoints,
                fragmentation_bp: stats.fragmentation,
                journal_bank: stats.active_journal_bank as u32,
            };
            match usr::write_struct(address, &info) {
                Ok(()) => 0,
                Err(error) => error,
            }
        }
        _ => ERR_INVALID,
    }
}

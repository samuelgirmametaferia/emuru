// src/memory/mod.rs

pub mod address;
pub mod allocator;
pub mod pmm;
pub mod slab;
pub mod uefi;
pub mod usercopy;
pub mod vmm;

pub use address::{PhysAddr, VirtAddr};
pub use allocator::{init as init_allocator, KernelAllocator};
pub use pmm::{allocate_frame, free_frame};
pub use slab::KERNEL_CACHES;
pub use uefi::EfiMemoryDescriptor;
pub use usercopy::{copy_from_user, copy_to_user, validate_user_range, UserCopyError};
pub use vmm::{flags as page_flags, PageTable, VmmManager};

use crate::MmpT;

/// Global memory statistics structure cataloged during kernel bootstrap
#[derive(Debug, Clone, Copy)]
pub struct MemoryStats {
    pub total_ram_bytes: u64,
    pub total_usable_bytes: u64,
    pub descriptor_count: u64,
}

static mut MEMORY_STATS: MemoryStats = MemoryStats {
    total_ram_bytes: 0,
    total_usable_bytes: 0,
    descriptor_count: 0,
};

/// Initializes the complete 3-Tier memory subsystem during kernel bootstrap.
///
/// # Safety
/// This function performs raw pointer dereferencing of the UEFI memory map buffer
/// handed off by the bootloader and configures global memory state. It must be
/// executed exactly once during early kernel startup before any allocations are made.
pub const MAX_MEMORY_DESCRIPTORS: usize = 1024;
pub unsafe fn init(mmp: &MmpT, fb_base: u64, fb_size: u64, hhdm_offset: u64) -> MemoryStats {
    let descriptor_count = (mmp.map_size / mmp.desc_size) as usize;
    assert!(
        descriptor_count <= MAX_MEMORY_DESCRIPTORS,
        "UEFI memory map exceeds Emuru's descriptor capacity"
    );

    let mut normalized: [EfiMemoryDescriptor; MAX_MEMORY_DESCRIPTORS] = [EfiMemoryDescriptor {
        memory_type: 0,
        pad: 0,
        phys_start: 0,
        virt_start: 0,
        number_of_pages: 0,
        attribute: 0,
    };
        MAX_MEMORY_DESCRIPTORS];

    let actual_count = descriptor_count;

    for i in 0..actual_count {
        let raw_ptr = (mmp.map_addr + (i as u64) * mmp.desc_size) as *const EfiMemoryDescriptor;
        normalized[i] = core::ptr::read_unaligned(raw_ptr);
    }

    let descriptors = &normalized[..actual_count];

    let mut total_usable_bytes: u64 = 0;
    let mut total_ram_bytes: u64 = 0;

    for desc in descriptors {
        let size = desc.byte_size();
        total_ram_bytes += size;

        if desc.is_usable() {
            total_usable_bytes += size;
        }
    }

    // ==========================================
    // MEMORY SUBSYSTEM BOOT SEQUENCE
    // ==========================================
    // 1. Initialize Tier 1: Physical Memory Manager (Buddy Allocator)
    pmm::init(descriptors);

    // Initialize global allocator HHDM offset
    allocator::init(hhdm_offset);
    // 3. Virtual Memory Manager (VMM) and HHDM bindings are initialized for active paging.
    vmm::init(hhdm_offset, descriptors, fb_base, fb_size);

    let stats = MemoryStats {
        total_ram_bytes,
        total_usable_bytes,
        descriptor_count: actual_count as u64,
    };

    MEMORY_STATS = stats;
    stats
}

/// Returns the global memory statistics cataloged during boot initialization.
pub fn get_memory_stats() -> Option<MemoryStats> {
    unsafe {
        if MEMORY_STATS.total_ram_bytes > 0 {
            Some(MEMORY_STATS)
        } else {
            None
        }
    }
}

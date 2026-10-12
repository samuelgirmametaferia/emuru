use super::address::PhysAddr;
use super::uefi::EfiMemoryDescriptor;
use crate::serial_log;
use crate::sync::IrqSafeSpinlock;
use core::sync::atomic::{AtomicU64, Ordering};

/// Orders 0..27 cover allocations from 4 KiB through 512 GiB.
const MAX_ORDER: usize = 28;
pub const MAX_ALLOCATION_ORDER: usize = MAX_ORDER - 1;
const PAGE_SIZE: u64 = 4096;
const LOW_MEMORY_RESERVE: u64 = 0x10_0000;
const MAX_USABLE_REGIONS: usize = 1024;

/// Free-list nodes live in the free frames themselves. Links are physical
/// addresses, not process pointers, so switching away from the firmware's
/// identity map cannot corrupt the allocator.
#[repr(C)]
struct FreeBlockNode {
    prev: u64,
    next: u64,
}

/// Zero during firmware bootstrap, then the permanent higher-half direct-map
/// base once Emuru installs its own page tables.
static DIRECT_MAP_OFFSET: AtomicU64 = AtomicU64::new(0);

#[derive(Clone, Copy)]
struct UsableRegion {
    start: u64,
    end: u64,
}

impl UsableRegion {
    const EMPTY: Self = Self { start: 0, end: 0 };

    #[inline]
    fn contains_range(&self, start: u64, size: u64) -> bool {
        start >= self.start && start.checked_add(size).is_some_and(|end| end <= self.end)
    }
}

#[derive(Debug, Clone, Copy)]
pub struct PmmStats {
    pub total_frames: u64,
    pub allocated_frames: u64,
    pub free_frames: u64,
    pub usable_regions: usize,
    pub highest_address: u64,
}

pub struct BuddyAllocator {
    free_lists: [u64; MAX_ORDER],
    regions: [UsableRegion; MAX_USABLE_REGIONS],
    region_count: usize,
    initialized: bool,
    total_frames: u64,
    allocated_frames: u64,
    highest_address: u64,
}

static PMM: IrqSafeSpinlock<BuddyAllocator> = IrqSafeSpinlock::new(BuddyAllocator::new());

impl BuddyAllocator {
    pub const fn new() -> Self {
        Self {
            free_lists: [0; MAX_ORDER],
            regions: [UsableRegion::EMPTY; MAX_USABLE_REGIONS],
            region_count: 0,
            initialized: false,
            total_frames: 0,
            allocated_frames: 0,
            highest_address: 0,
        }
    }

    pub unsafe fn init(&mut self, descriptors: &[EfiMemoryDescriptor]) {
        assert!(!self.initialized, "PMM initialized more than once");
        serial_log!("PMM: initializing region-aware buddy allocator");

        for desc in descriptors {
            if !desc.is_usable() {
                continue;
            }

            // Permanently reserve the first MiB. It contains firmware data and
            // Emuru's AP trampoline/parameter page and must never reach the heap.
            let mut start = desc.phys_start().align_up(PAGE_SIZE).as_u64();
            let end = desc.phys_end().align_down(PAGE_SIZE).as_u64();
            start = core::cmp::max(start, LOW_MEMORY_RESERVE);
            if start >= end {
                continue;
            }

            assert!(
                self.region_count < MAX_USABLE_REGIONS,
                "PMM usable-region table exhausted"
            );
            self.regions[self.region_count] = UsableRegion { start, end };
            self.region_count += 1;
            self.total_frames += (end - start) / PAGE_SIZE;
            self.highest_address = core::cmp::max(self.highest_address, end);

            let mut current = start;
            while current < end {
                let remaining = end - current;
                let mut order = MAX_ORDER - 1;
                while order > 0 {
                    let block_size = PAGE_SIZE << order;
                    if block_size <= remaining && current % block_size == 0 {
                        break;
                    }
                    order -= 1;
                }
                self.push_free_block(PhysAddr::new(current), order);
                current += PAGE_SIZE << order;
            }
        }

        self.initialized = true;
        serial_log!(
            "PMM: ready frames={} regions={} highest={:#x}",
            self.total_frames,
            self.region_count,
            self.highest_address
        );
    }

    pub unsafe fn allocate(&mut self, target_order: usize) -> Option<PhysAddr> {
        if !self.initialized || target_order >= MAX_ORDER {
            return None;
        }

        let mut current_order = target_order;
        while current_order < MAX_ORDER && self.free_lists[current_order] == 0 {
            current_order += 1;
        }
        if current_order == MAX_ORDER {
            return None;
        }

        self.allocate_from(self.free_lists[current_order], current_order, target_order)
    }

    /// Allocates a block whose returned range ends below `max_exclusive`.
    /// Used by architecture bootstrap structures such as the PML4 loaded by
    /// the AP trampoline before it reaches 64-bit mode.
    pub unsafe fn allocate_below(
        &mut self,
        target_order: usize,
        max_exclusive: u64,
    ) -> Option<PhysAddr> {
        if !self.initialized || target_order >= MAX_ORDER {
            return None;
        }

        let target_size = PAGE_SIZE << target_order;
        for current_order in target_order..MAX_ORDER {
            let mut phys = self.free_lists[current_order];
            while phys != 0 {
                if phys
                    .checked_add(target_size)
                    .is_some_and(|end| end <= max_exclusive)
                {
                    return self.allocate_from(phys, current_order, target_order);
                }
                phys = (*node_ptr(phys)).next;
            }
        }
        None
    }

    unsafe fn allocate_from(
        &mut self,
        block_phys: u64,
        mut current_order: usize,
        target_order: usize,
    ) -> Option<PhysAddr> {
        let block_addr = PhysAddr::new(block_phys);
        self.unlink_node(block_phys, current_order);

        while current_order > target_order {
            current_order -= 1;
            let buddy_addr = block_addr + (PAGE_SIZE << current_order);
            self.push_free_block(buddy_addr, current_order);
        }

        self.allocated_frames = self.allocated_frames.saturating_add(1u64 << target_order);
        Some(block_addr)
    }

    pub unsafe fn free(&mut self, addr: PhysAddr, original_order: usize) -> bool {
        if !self.initialized || original_order >= MAX_ORDER {
            return false;
        }

        let original_size = PAGE_SIZE << original_order;
        let raw_addr = addr.as_u64();
        if raw_addr % original_size != 0 || self.region_for(raw_addr, original_size).is_none() {
            serial_log!(
                "PMM: rejected invalid free addr={:#x} order={}",
                raw_addr,
                original_order
            );
            return false;
        }
        if self.range_is_already_free(raw_addr, original_size) {
            serial_log!(
                "PMM: rejected overlapping/double free addr={:#x} order={}",
                raw_addr,
                original_order
            );
            return false;
        }

        let mut current_addr = raw_addr;
        let mut order = original_order;
        while order < MAX_ORDER - 1 {
            let block_size = PAGE_SIZE << order;
            let buddy_addr = current_addr ^ block_size;
            if !self.same_region(current_addr, buddy_addr, block_size)
                || !self.free_list_contains(buddy_addr, order)
            {
                break;
            }

            self.remove_free_block(PhysAddr::new(buddy_addr), order);
            current_addr = core::cmp::min(current_addr, buddy_addr);
            order += 1;
        }

        self.push_free_block(PhysAddr::new(current_addr), order);
        self.allocated_frames = self.allocated_frames.saturating_sub(1u64 << original_order);
        true
    }

    fn stats(&self) -> PmmStats {
        PmmStats {
            total_frames: self.total_frames,
            allocated_frames: self.allocated_frames,
            free_frames: self.total_frames.saturating_sub(self.allocated_frames),
            usable_regions: self.region_count,
            highest_address: self.highest_address,
        }
    }

    fn region_for(&self, start: u64, size: u64) -> Option<usize> {
        self.regions[..self.region_count]
            .iter()
            .position(|region| region.contains_range(start, size))
    }

    fn same_region(&self, first: u64, second: u64, block_size: u64) -> bool {
        self.region_for(first, block_size) == self.region_for(second, block_size)
    }

    unsafe fn free_list_contains(&self, addr: u64, order: usize) -> bool {
        let mut node = self.free_lists[order];
        while node != 0 {
            if node == addr {
                return true;
            }
            node = (*node_ptr(node)).next;
        }
        false
    }

    unsafe fn range_is_already_free(&self, start: u64, size: u64) -> bool {
        let end = start + size;
        for order in 0..MAX_ORDER {
            let block_size = PAGE_SIZE << order;
            let mut node = self.free_lists[order];
            while node != 0 {
                let free_start = node;
                let free_end = free_start + block_size;
                if start < free_end && free_start < end {
                    return true;
                }
                node = (*node_ptr(node)).next;
            }
        }
        false
    }

    unsafe fn push_free_block(&mut self, addr: PhysAddr, order: usize) {
        let phys = addr.as_u64();
        let node = node_ptr(phys);
        (*node).prev = 0;
        (*node).next = self.free_lists[order];
        if self.free_lists[order] != 0 {
            (*node_ptr(self.free_lists[order])).prev = phys;
        }
        self.free_lists[order] = phys;
    }

    unsafe fn unlink_node(&mut self, phys: u64, order: usize) {
        let node = node_ptr(phys);
        let prev = (*node).prev;
        let next = (*node).next;
        if prev == 0 {
            self.free_lists[order] = next;
        } else {
            (*node_ptr(prev)).next = next;
        }
        if next != 0 {
            (*node_ptr(next)).prev = prev;
        }
    }

    unsafe fn remove_free_block(&mut self, addr: PhysAddr, order: usize) {
        self.unlink_node(addr.as_u64(), order);
    }
}

#[inline]
fn node_ptr(phys: u64) -> *mut FreeBlockNode {
    (phys + DIRECT_MAP_OFFSET.load(Ordering::Relaxed)) as *mut FreeBlockNode
}

pub unsafe fn init(descriptors: &[EfiMemoryDescriptor]) {
    PMM.lock().init(descriptors);
}

/// Moves intrusive free-list access onto the permanent higher-half direct map.
/// Must be called immediately after the new CR3 becomes active.
pub unsafe fn use_direct_map(offset: u64) {
    assert!(offset != 0, "PMM direct-map offset must be nonzero");
    DIRECT_MAP_OFFSET.store(offset, Ordering::Release);
}

pub unsafe fn allocate_frame(order: usize) -> Option<PhysAddr> {
    PMM.lock().allocate(order)
}

pub unsafe fn allocate_frame_below(order: usize, max_exclusive: u64) -> Option<PhysAddr> {
    PMM.lock().allocate_below(order, max_exclusive)
}

pub unsafe fn free_frame(addr: PhysAddr, order: usize) {
    let _ = PMM.lock().free(addr, order);
}

pub fn stats() -> PmmStats {
    PMM.lock().stats()
}

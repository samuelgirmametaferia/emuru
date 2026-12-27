use super::address::{PhysAddr, VirtAddr};
use super::pmm;
use crate::sync::IrqSafeSpinlock;

const PAGE_SIZE: usize = 4096;

const SLAB_MAGIC: u64 = 0x534C_4142_454D_5552;

/// Represents a single unallocated object slot header within a slab page
#[repr(C)]
pub struct SlabNode {
    pub next: *mut SlabNode,
}

/// Metadata header stored at the very beginning of each 4 KiB slab page.
/// This allows O(1) page recovery, tracking, and object boundary lookup.
#[repr(C)]
pub struct SlabPage {
    pub magic: u64,
    pub object_size: usize,
    pub next: *mut SlabPage,
    pub prev: *mut SlabPage,
    pub free_list: *mut SlabNode,
    pub free_count: usize,
    pub total_objects: usize,
}

/// Fixed-size objects carved from 4 KiB pages
pub struct SlabCache {
    object_size: usize,
    slab_list: *mut SlabPage,
}

unsafe impl Send for SlabCache {}

impl SlabCache {
    pub const fn new(object_size: usize) -> Self {
        let min_size = if object_size < core::mem::size_of::<*mut SlabNode>() {
            core::mem::size_of::<*mut SlabNode>()
        } else {
            object_size
        };

        // Align object size to at least 8 bytes for performance
        let aligned_size = (min_size + 7) & !7;

        Self {
            object_size: aligned_size,
            slab_list: core::ptr::null_mut(),
        }
    }

    /// Where a page's objects start: past the header, at a multiple of their
    /// (power-of-two) size, so each object is aligned to that size.
    fn first_object(&self) -> usize {
        core::mem::size_of::<SlabPage>().next_multiple_of(self.object_size)
    }

    /// Allocates a fixed-size object slot from the slab cache in O(1) time
    pub unsafe fn allocate(&mut self, hhdm_offset: u64) -> *mut u8 {
        // 1. Search the existing slab pages for one with available free slots
        let mut curr_slab = self.slab_list;
        while !curr_slab.is_null() {
            if !(*curr_slab).free_list.is_null() {
                // Pop the free object from this slab's free list
                let obj_node = (*curr_slab).free_list;
                (*curr_slab).free_list = (*obj_node).next;
                (*curr_slab).free_count -= 1;
                return obj_node as *mut u8;
            }
            curr_slab = (*curr_slab).next;
        }

        // 2. If no free slots exist across any slab page, allocate a new 4 KiB physical page from PMM
        let phys_frame = match pmm::allocate_frame(0) {
            Some(frame) => frame,
            None => return core::ptr::null_mut(), // Out of Memory (OOM)
        };

        let slab_virt = match VirtAddr::new(phys_frame.as_u64()).checked_add(hhdm_offset) {
            Some(v) => v.as_mut_ptr::<u8>(),
            None => {
                pmm::free_frame(phys_frame, 0);
                return core::ptr::null_mut();
            }
        };
        let slab_page_ptr = slab_virt as *mut SlabPage;

        // Calculate layout space after the header
        let header_size = self.first_object();
        let usable_start = slab_virt.add(header_size);
        let usable_space = PAGE_SIZE - header_size;
        let total_objects = usable_space / self.object_size;

        if total_objects == 0 {
            pmm::free_frame(phys_frame, 0);
            return core::ptr::null_mut();
        }

        // Initialize the SlabPage header
        (*slab_page_ptr).magic = SLAB_MAGIC;
        (*slab_page_ptr).object_size = self.object_size;
        (*slab_page_ptr).next = self.slab_list;
        (*slab_page_ptr).prev = core::ptr::null_mut();
        (*slab_page_ptr).free_count = total_objects - 1; // 1 will be allocated immediately
        (*slab_page_ptr).total_objects = total_objects;
        (*slab_page_ptr).free_list = core::ptr::null_mut();

        // Link the remaining objects into the free list
        let mut head_free: *mut SlabNode = core::ptr::null_mut();
        for i in (1..total_objects).rev() {
            let obj_ptr = usable_start.add(i * self.object_size) as *mut SlabNode;
            (*obj_ptr).next = head_free;
            head_free = obj_ptr;
        }

        (*slab_page_ptr).free_list = head_free;

        // Link the new slab page into the cache's slab list
        if !self.slab_list.is_null() {
            (*self.slab_list).prev = slab_page_ptr;
        }
        self.slab_list = slab_page_ptr;

        // Return the first object slot
        usable_start as *mut u8
    }

    /// Returns an object back to its respective slab cache in O(1) time
    pub unsafe fn free(&mut self, ptr: *mut u8, hhdm_offset: u64) {
        if ptr.is_null() {
            return;
        }

        // Align pointer down using VirtAddr to find the 4 KiB base slab page virtual address
        let slab_page_virt = VirtAddr::new(ptr as u64).align_down(PAGE_SIZE as u64);
        let slab_page_ptr = slab_page_virt.as_mut_ptr::<SlabPage>();

        if (*slab_page_ptr).magic != SLAB_MAGIC || (*slab_page_ptr).object_size != self.object_size
        {
            return;
        }

        let header_size = self.first_object();
        let object_offset =
            (ptr as usize).saturating_sub(slab_page_virt.as_u64() as usize + header_size);
        if object_offset % self.object_size != 0 || object_offset >= PAGE_SIZE - header_size {
            return;
        }

        // Reject a repeated free before it can create a cyclic free list.
        let mut free_node = (*slab_page_ptr).free_list;
        while !free_node.is_null() {
            if free_node as *mut u8 == ptr {
                return;
            }
            free_node = (*free_node).next;
        }

        // Push the object back onto the slab page's free list
        let node = ptr as *mut SlabNode;
        (*node).next = (*slab_page_ptr).free_list;
        (*slab_page_ptr).free_list = node;
        (*slab_page_ptr).free_count += 1;

        // If the entire slab page is now free, unlink and return it to the PMM
        if (*slab_page_ptr).free_count == (*slab_page_ptr).total_objects {
            let prev = (*slab_page_ptr).prev;
            let next = (*slab_page_ptr).next;

            if !prev.is_null() {
                (*prev).next = next;
            } else {
                self.slab_list = next;
            }

            if !next.is_null() {
                (*next).prev = prev;
            }

            // Free the underlying 4 KiB physical frame back to Tier 1 PMM
            let phys_addr = match slab_page_virt.checked_sub(hhdm_offset) {
                Some(v) => PhysAddr::new(v.as_u64()),
                None => return,
            };
            (*slab_page_ptr).magic = 0;
            pmm::free_frame(phys_addr, 0);
        }
    }
}

/// One cache per size class the global allocator uses
pub struct KernelCaches {
    pub cache_32: SlabCache,
    pub cache_64: SlabCache,
    pub cache_128: SlabCache,
    pub cache_256: SlabCache,
    pub cache_512: SlabCache,
    pub cache_1024: SlabCache,
}

unsafe impl Send for KernelCaches {}

impl KernelCaches {
    pub const fn new() -> Self {
        Self {
            cache_32: SlabCache::new(32),
            cache_64: SlabCache::new(64),
            cache_128: SlabCache::new(128),
            cache_256: SlabCache::new(256),
            cache_512: SlabCache::new(512),
            cache_1024: SlabCache::new(1024),
        }
    }
}

pub static KERNEL_CACHES: IrqSafeSpinlock<KernelCaches> = IrqSafeSpinlock::new(KernelCaches::new());

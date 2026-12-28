use super::address::{PhysAddr, VirtAddr};
use super::pmm;
use super::slab::KERNEL_CACHES;
use core::alloc::{GlobalAlloc, Layout};
use core::sync::atomic::{AtomicU64, Ordering};

const PAGE_SIZE: u64 = 4096;

pub struct KernelAllocator;

static HHDM_OFFSET: AtomicU64 = AtomicU64::new(0);

const LARGE_ALLOCATION_MAGIC: u32 = 0x454D_5552;

#[repr(C)]
#[derive(Clone, Copy)]
struct LargeAllocationHeader {
    phys_base: u64,
    order: u32,
    magic: u32,
}

/// Configures the Higher Half Direct Map (HHDM) offset required for allocator pointer translations.
pub unsafe fn init(hhdm_offset: u64) {
    HHDM_OFFSET.store(hhdm_offset, Ordering::Release);
}

#[global_allocator]
static ALLOCATOR: KernelAllocator = KernelAllocator;

unsafe impl GlobalAlloc for KernelAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let align = layout.align();
        // A slab class is aligned to its size, so alignment only picks the class.
        let size = layout.size().max(align);
        let hhdm = HHDM_OFFSET.load(Ordering::Acquire);
        if hhdm == 0 || size == 0 {
            return core::ptr::null_mut();
        }

        // If the size or alignment exceeds the slab limits,
        // fall back to direct PMM frame allocation with an 8-byte metadata header.
        if size > 1024 {
            // When allocating via PMM pages, ensure the returned pointer satisfies
            // the requested alignment. Reserve space for a usize header immediately
            // before the returned pointer so deallocation can recover the order.
            let header_size = core::mem::size_of::<LargeAllocationHeader>();

            // We need extra slack to align the payload after the header.
            let total_size = match size
                .checked_add(header_size)
                .and_then(|v| v.checked_add(align - 1))
            {
                Some(total) => total,
                None => return core::ptr::null_mut(),
            };
            let pages = (total_size as u64 + PAGE_SIZE - 1) / PAGE_SIZE;

            // Compute smallest order such that PAGE_SIZE << order >= pages * PAGE_SIZE
            let mut order = 0usize;
            while ((PAGE_SIZE as usize) << order) < (pages as usize * PAGE_SIZE as usize)
                && order < 27
            {
                order += 1;
            }
            if ((PAGE_SIZE as usize) << order) < total_size {
                return core::ptr::null_mut();
            }

            let phys_frame = match pmm::allocate_frame(order) {
                Some(frame) => frame,
                None => return core::ptr::null_mut(),
            };
            let base_virt = match VirtAddr::new(phys_frame.as_u64()).checked_add(hhdm) {
                Some(v) => v.as_u64(),
                None => {
                    pmm::free_frame(phys_frame, order);
                    return core::ptr::null_mut();
                }
            };

            // Compute aligned payload pointer after header
            let payload_start = base_virt + header_size as u64;
            let aligned_payload =
                ((payload_start + (align as u64 - 1)) & !((align as u64) - 1)) as u64;
            let header_ptr = (aligned_payload - header_size as u64) as *mut LargeAllocationHeader;

            // Store allocation order in header for dealloc
            unsafe {
                core::ptr::write(
                    header_ptr,
                    LargeAllocationHeader {
                        phys_base: phys_frame.as_u64(),
                        order: order as u32,
                        magic: LARGE_ALLOCATION_MAGIC,
                    },
                );
            }

            return aligned_payload as *mut u8;
        }

        let mut caches = KERNEL_CACHES.lock();
        let ptr = if size <= 32 {
            caches.cache_32.allocate(hhdm)
        } else if size <= 64 {
            caches.cache_64.allocate(hhdm)
        } else if size <= 128 {
            caches.cache_128.allocate(hhdm)
        } else if size <= 256 {
            caches.cache_256.allocate(hhdm)
        } else if size <= 512 {
            caches.cache_512.allocate(hhdm)
        } else {
            caches.cache_1024.allocate(hhdm)
        };

        ptr
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        if ptr.is_null() {
            return;
        }

        let align = layout.align();
        // A slab class is aligned to its size, so alignment only picks the class.
        let size = layout.size().max(align);
        let hhdm = HHDM_OFFSET.load(Ordering::Acquire);

        if size > 1024 {
            let header_ptr = ptr.sub(core::mem::size_of::<LargeAllocationHeader>())
                as *const LargeAllocationHeader;
            let header = core::ptr::read(header_ptr);
            if header.magic != LARGE_ALLOCATION_MAGIC {
                return;
            }
            pmm::free_frame(PhysAddr::new(header.phys_base), header.order as usize);
            return;
        }

        let mut caches = KERNEL_CACHES.lock();
        if size <= 32 {
            caches.cache_32.free(ptr, hhdm);
        } else if size <= 64 {
            caches.cache_64.free(ptr, hhdm);
        } else if size <= 128 {
            caches.cache_128.free(ptr, hhdm);
        } else if size <= 256 {
            caches.cache_256.free(ptr, hhdm);
        } else if size <= 512 {
            caches.cache_512.free(ptr, hhdm);
        } else {
            caches.cache_1024.free(ptr, hhdm);
        }
    }
}

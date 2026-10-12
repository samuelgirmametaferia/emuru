// src/objects/memory.rs

use crate::objects::{EmuruObject, PrincipalId};
use alloc::vec::Vec;
use core::fmt;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

// ============================================================================
// Constants & Type IDs
// ============================================================================

/// Unique compile-time Type ID for a raw Physical Memory Frame.
pub const TYPE_ID_PHYS_FRAME: u16 = 0x0200;

/// Unique compile-time Type ID for a Virtual Memory Region (VMO).
pub const TYPE_ID_VIRT_REGION: u16 = 0x0201;
pub const TYPE_ID_SHARED_MEMORY: u16 = 0x0203;

// ============================================================================
// Memory Protection & Behavior Flags
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(transparent)]
pub struct MemoryFlags(u32);

impl MemoryFlags {
    pub const NONE: Self = Self(0);
    pub const READ: Self = Self(1 << 0);
    pub const WRITE: Self = Self(1 << 1);
    pub const EXECUTE: Self = Self(1 << 2);
    pub const USER: Self = Self(1 << 3);
    pub const UNCACHEABLE: Self = Self(1 << 4); // For MMIO / Device RAM
    pub const COW: Self = Self(1 << 5); // Copy-On-Write
    pub const SHARED: Self = Self(1 << 6); // Cross-process shared memory

    #[inline(always)]
    pub const fn empty() -> Self {
        Self::NONE
    }

    #[inline(always)]
    pub const fn contains(self, other: Self) -> bool {
        (self.0 & other.0) == other.0
    }

    #[inline(always)]
    pub const fn bits(self) -> u32 {
        self.0
    }

    #[inline(always)]
    pub const fn from_bits_truncate(bits: u32) -> Self {
        Self(bits)
    }

    /// Enforces W^X (Write XOR Execute) policy natively.
    #[inline(always)]
    pub const fn is_wx_safe(self) -> bool {
        !(self.contains(Self::WRITE) && self.contains(Self::EXECUTE))
    }
}

impl core::ops::BitOr for MemoryFlags {
    type Output = Self;
    #[inline(always)]
    fn bitor(self, rhs: Self) -> Self {
        Self(self.0 | rhs.0)
    }
}

impl fmt::Debug for MemoryFlags {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "{}{}{}{}{}{}",
            if self.contains(Self::READ) { "R" } else { "-" },
            if self.contains(Self::WRITE) { "W" } else { "-" },
            if self.contains(Self::EXECUTE) {
                "X"
            } else {
                "-"
            },
            if self.contains(Self::USER) { "U" } else { "S" }, // User vs Supervisor
            if self.contains(Self::UNCACHEABLE) {
                "C"
            } else {
                "-"
            },
            if self.contains(Self::COW) { "+" } else { "-" },
        )
    }
}

// ============================================================================
// Physical Frame Object
// ============================================================================

/// Represents a contiguous block of hardware physical memory (typically 4KB).
/// Handled by the PMM and used directly for DMA or HHDM direct mappings.
#[derive(Debug)]
pub struct PhysicalFrame {
    /// The absolute hardware physical address.
    paddr: u64,
    /// Size of the frame in bytes.
    size: usize,
    /// Marks if this frame is actively held by a kernel component or object.
    active: bool,
}

// Ensure safe transfer across kernel boundaries.
unsafe impl Send for PhysicalFrame {}
unsafe impl Sync for PhysicalFrame {}

impl PhysicalFrame {
    /// Creates a new physical frame object representation.
    /// Caller must guarantee `paddr` is page-aligned and available in the PMM.
    #[inline(always)]
    pub const fn new(paddr: u64, size: usize) -> Self {
        Self {
            paddr,
            size,
            active: true,
        }
    }

    /// Returns the physical address.
    #[inline(always)]
    pub const fn address(&self) -> u64 {
        self.paddr
    }

    /// Returns the size of the physical frame.
    #[inline(always)]
    pub const fn size(&self) -> usize {
        self.size
    }

    /// Calculates the Higher Half Direct Map (HHDM) virtual address for this frame,
    /// allowing the kernel to directly read/write physical memory safely.
    #[inline(always)]
    pub const fn hhdm_vaddr(&self, hhdm_base: u64) -> u64 {
        self.paddr + hhdm_base
    }
}

impl EmuruObject for PhysicalFrame {
    const TYPE_ID: u16 = TYPE_ID_PHYS_FRAME;

    /// Marks the frame as destroyed.
    /// In the overarching kernel, the Slab Manager observing this object's destruction
    /// will push `self.paddr` back onto the PMM's free stack.
    fn destroy(&mut self) {
        self.active = false;
        self.paddr = 0;
        self.size = 0;
    }
}

// ============================================================================
// Virtual Memory Region Object (VMO)
// ============================================================================

/// Represents a contiguous slice of a task's virtual address space.
/// This is the exact object your `vector 14` page fault handler queries to determine
/// if an unmapped memory access should trigger a self-healing allocation or a segfault.
#[derive(Debug)]
pub struct VirtualRegion {
    /// Start virtual address. Must be page-aligned.
    vaddr: u64,
    /// Total length of the region in bytes.
    size: usize,
    /// Execution and access permissions.
    flags: MemoryFlags,
    /// Is the object valid and active in the arena?
    active: bool,
}

impl VirtualRegion {
    /// Creates a new virtual memory region tracking object.
    #[inline(always)]
    pub const fn new(vaddr: u64, size: usize, flags: MemoryFlags) -> Self {
        Self {
            vaddr,
            size,
            flags,
            active: true,
        }
    }

    /// Checks if a given virtual address falls inside this memory region.
    /// Crucial for $O(1)$ bounds checking in the page-fault handler.
    #[inline(always)]
    pub const fn contains(&self, address: u64) -> bool {
        self.active && address >= self.vaddr && address < (self.vaddr + self.size as u64)
    }

    /// Retrieves the exact permissions configured for this region.
    #[inline(always)]
    pub const fn permissions(&self) -> MemoryFlags {
        self.flags
    }

    /// Base virtual address of the region.
    #[inline(always)]
    pub const fn base_address(&self) -> u64 {
        self.vaddr
    }

    /// Length of the region.
    #[inline(always)]
    pub const fn size(&self) -> usize {
        self.size
    }

    /// Updates the protection flags for this region (e.g., `mprotect` equivalent).
    /// Prevents violation of the $W \oplus X$ security policy.
    #[inline(always)]
    pub fn modify_permissions(&mut self, new_flags: MemoryFlags) -> Result<(), &'static str> {
        if !self.active {
            return Err("Cannot modify inactive region");
        }
        if !new_flags.is_wx_safe() {
            return Err("W^X Policy Violation: Cannot map region as both Writable and Executable");
        }
        self.flags = new_flags;
        Ok(())
    }
}

impl EmuruObject for VirtualRegion {
    const TYPE_ID: u16 = TYPE_ID_VIRT_REGION;

    /// Cleans up the Virtual Region.
    /// The VMM observing this drop will walk the page tables and unmap any
    /// physical frames backing the `vaddr .. vaddr + size` range, flushing the TLB.
    fn destroy(&mut self) {
        self.active = false;
        self.vaddr = 0;
        self.size = 0;
        self.flags = MemoryFlags::NONE;
    }
}

// ============================================================================
// Shared and pinned memory object
// ============================================================================

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum MemoryResidency {
    Pageable = 1,
    Pinned = 2,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SharedMemoryExtent {
    pub physical: u64,
    pub order: u8,
}

impl SharedMemoryExtent {
    pub const fn bytes(self) -> u64 {
        4096u64 << self.order
    }
}

/// Physical backing that can be mapped into multiple address spaces and into a
/// device domain. Large regions use buddy extents instead of one metadata item
/// per 4 KiB page, keeping the representation practical at model-scale sizes.
pub struct SharedMemoryObject {
    owner: PrincipalId,
    size: u64,
    flags: MemoryFlags,
    residency: MemoryResidency,
    extents: Vec<SharedMemoryExtent>,
    mappings: AtomicU32,
    active: AtomicBool,
}

unsafe impl Send for SharedMemoryObject {}
unsafe impl Sync for SharedMemoryObject {}

impl fmt::Debug for SharedMemoryObject {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("SharedMemoryObject")
            .field("owner", &self.owner)
            .field("size", &self.size)
            .field("flags", &self.flags)
            .field("residency", &self.residency)
            .field("extent_count", &self.extents.len())
            .field("mappings", &self.mapping_count())
            .field("active", &self.is_active())
            .finish()
    }
}

impl SharedMemoryObject {
    /// Allocates explicitly sized, page-aligned backing. Execution is forbidden
    /// because shared GPU and IPC buffers are data, never executable images.
    ///
    /// # Safety
    /// The PMM and higher-half direct map must already be initialized.
    pub unsafe fn allocate(
        owner: PrincipalId,
        size: u64,
        flags: MemoryFlags,
        residency: MemoryResidency,
    ) -> Result<Self, &'static str> {
        if size == 0
            || size & 4095 != 0
            || !flags.contains(MemoryFlags::SHARED)
            || !flags.contains(MemoryFlags::READ)
            || flags.contains(MemoryFlags::EXECUTE)
            || !flags.is_wx_safe()
        {
            return Err("shared memory: invalid explicit layout");
        }
        let mut remaining_pages = size / 4096;
        let mut extents: Vec<SharedMemoryExtent> = Vec::new();
        while remaining_pages != 0 {
            let largest = (63 - remaining_pages.leading_zeros() as usize)
                .min(crate::memory::pmm::MAX_ALLOCATION_ORDER);
            let mut order = largest;
            let extent = loop {
                if let Some(physical) = crate::memory::pmm::allocate_frame(order) {
                    break Some(SharedMemoryExtent {
                        physical: physical.as_u64(),
                        order: order as u8,
                    });
                }
                if order == 0 {
                    break None;
                }
                order -= 1;
            };
            let Some(extent) = extent else {
                for allocated in extents.drain(..) {
                    crate::memory::pmm::free_frame(
                        crate::memory::PhysAddr::new(allocated.physical),
                        allocated.order as usize,
                    );
                }
                return Err("shared memory: physical allocation failed");
            };
            core::ptr::write_bytes(
                (crate::memory::vmm::get_hhdm_offset() + extent.physical) as *mut u8,
                0,
                extent.bytes() as usize,
            );
            remaining_pages -= 1u64 << extent.order;
            extents.push(extent);
        }
        Ok(Self {
            owner,
            size,
            flags,
            residency,
            extents,
            mappings: AtomicU32::new(0),
            active: AtomicBool::new(true),
        })
    }

    pub const fn owner(&self) -> PrincipalId {
        self.owner
    }
    pub const fn size(&self) -> u64 {
        self.size
    }
    pub const fn flags(&self) -> MemoryFlags {
        self.flags
    }
    pub const fn residency(&self) -> MemoryResidency {
        self.residency
    }
    pub fn extents(&self) -> &[SharedMemoryExtent] {
        &self.extents
    }
    pub fn mapping_count(&self) -> u32 {
        self.mappings.load(Ordering::Acquire)
    }
    pub fn is_active(&self) -> bool {
        self.active.load(Ordering::Acquire)
    }

    pub fn acquire_mapping(&self) -> bool {
        if !self.is_active() {
            return false;
        }
        self.mappings
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
                current.checked_add(1)
            })
            .is_ok()
    }

    pub fn release_mapping(&self) {
        let previous = self.mappings.fetch_sub(1, Ordering::AcqRel);
        debug_assert!(previous != 0);
    }

    /// Resolves a page without exposing a writable kernel virtual address.
    pub(crate) fn physical_page(&self, page_index: u64) -> Option<u64> {
        if !self.is_active() || page_index >= self.size / 4096 {
            return None;
        }
        let mut first_page = 0u64;
        for extent in &self.extents {
            let pages = 1u64 << extent.order;
            if page_index < first_page + pages {
                return Some(extent.physical + (page_index - first_page) * 4096);
            }
            first_page += pages;
        }
        None
    }

    /// Copies from shared backing through the direct map without ever making
    /// the userspace mapping executable or trusting a userspace pointer.
    pub(crate) fn read_at(&self, offset: u64, output: &mut [u8]) -> Result<(), &'static str> {
        let length = u64::try_from(output.len()).map_err(|_| "shared memory: read overflow")?;
        if !self.is_active()
            || offset.checked_add(length).is_none_or(|end| end > self.size)
        {
            return Err("shared memory: read outside object");
        }
        let hhdm = crate::memory::vmm::get_hhdm_offset();
        let mut copied = 0usize;
        while copied < output.len() {
            let absolute = offset + copied as u64;
            let page_offset = (absolute & 4095) as usize;
            let count = core::cmp::min(4096 - page_offset, output.len() - copied);
            let physical = self
                .physical_page(absolute / 4096)
                .ok_or("shared memory: missing backing page")?;
            unsafe {
                core::ptr::copy_nonoverlapping(
                    (hhdm + physical + page_offset as u64) as *const u8,
                    output[copied..].as_mut_ptr(),
                    count,
                );
            }
            copied += count;
        }
        Ok(())
    }

    unsafe fn release_backing(&mut self) {
        if !self.active.swap(false, Ordering::AcqRel) {
            return;
        }
        // A lifecycle bug must leak rather than turn an extant process or DMA
        // mapping into a use-after-free.
        if self.mapping_count() != 0 {
            return;
        }
        for extent in self.extents.drain(..) {
            crate::memory::pmm::free_frame(
                crate::memory::PhysAddr::new(extent.physical),
                extent.order as usize,
            );
        }
        self.size = 0;
    }
}

impl EmuruObject for SharedMemoryObject {
    const TYPE_ID: u16 = TYPE_ID_SHARED_MEMORY;

    fn destroy(&mut self) {
        unsafe { self.release_backing() }
    }
}

impl Drop for SharedMemoryObject {
    fn drop(&mut self) {
        unsafe { self.release_backing() }
    }
}

// src/objects/slab.rs

use crate::objects::{handle::TypedHandle, EmuruObject};
use alloc::alloc::{alloc, dealloc};
use alloc::boxed::Box;
use alloc::vec::Vec;
use core::alloc::Layout;
use core::mem::{self, MaybeUninit};
use core::ptr;

// ============================================================================
// Constants
// ============================================================================

/// Sentinel value indicating the end of the free list.
const SENTINEL_END: u32 = u32::MAX;

// ============================================================================
// Slot Architecture
// ============================================================================

/// A single entry within the Object Arena.
///
/// Uses `MaybeUninit` to guarantee we do not trigger zero-initialization
/// overhead on boot. If the slot is inactive, `next_free` points to the next
/// available index in the O(1) free-list.
#[derive(Debug)]
#[repr(C)]
pub struct Slot<T: EmuruObject> {
    data: MaybeUninit<T>,
    generation: u32,
    next_free: u32,
    is_active: bool,
}

// ============================================================================
// O(1) Object Arena (Slab Allocator)
// ============================================================================

/// A continuous, pre-mapped arena of hardware memory for a specific object type.
///
/// In Emuru, this is mapped directly into the Higher Half Direct Map (HHDM).
/// It hands out strictly typed, generation-tagged handles and guarantees $O(1)$
/// lookups and zero-fragmentation allocations.
pub struct ObjectArena<T: EmuruObject> {
    slots: *mut Slot<T>,
    capacity: u32,
    free_head: u32,
    active_count: u32,
    allocation_layout: Option<Layout>,
}

// Ensure the Arena can be safely shared across execution contexts
// (Note: The overarching kernel must wrap this in a Spinlock for concurrency).
unsafe impl<T: EmuruObject> Send for ObjectArena<T> {}
unsafe impl<T: EmuruObject> Sync for ObjectArena<T> {}

impl<T: EmuruObject> ObjectArena<T> {
    /// Calculates the exact number of bytes required to map this arena in the VMM.
    /// Your memory manager should call this to know how many pages to allocate.
    #[inline(always)]
    pub const fn required_bytes(capacity: u32) -> usize {
        (capacity as usize) * mem::size_of::<Slot<T>>()
    }

    /// Initializes a new Object Arena over a raw physical/HHDM memory region.
    ///
    /// # Safety
    /// `base_ptr` must be exclusively owned by this arena, correctly aligned for `Slot<T>`,
    /// and have at least `required_bytes(capacity)` of mapped backing memory.
    /// Initializes a new Object Arena over a correctly aligned memory region.
    pub unsafe fn init(base_ptr: *mut Slot<T>, capacity: u32) -> Self {
        let slots = base_ptr;
        let required_align = mem::align_of::<Slot<T>>();
        if capacity == 0 {
            panic!("ObjectArena::init: capacity must be > 0");
        }
        if capacity > 0x0100_0000 {
            panic!("ObjectArena::init: capacity exceeds 24-bit handle index space");
        }

        let original_ptr_usize = slots as usize;
        if (original_ptr_usize % required_align) != 0 {
            panic!(
                "ObjectArena::init: base_ptr={:p} is not aligned to {} bytes. Pass a layout-safe buffer with correct alignment.",
                slots,
                required_align
            );
        }

        let slots_ptr_aligned = slots;
        let final_capacity = capacity;

        // Wire up the O(1) free-list during boot, validating each slot pointer
        for i in 0..final_capacity {
            let next = if i == final_capacity - 1 {
                SENTINEL_END
            } else {
                i + 1
            };
            let slot_ptr = slots_ptr_aligned.add(i as usize);

            // Slot pointer should be aligned by construction, but sanity check
            if (slot_ptr as usize) % required_align != 0 {
                panic!(
                    "ObjectArena::init: slot {} at {:p} is not aligned to {} bytes",
                    i, slot_ptr, required_align
                );
            }

            // Initialize the raw slot without relying on default zeroing.
            ptr::write(
                slot_ptr,
                Slot {
                    data: MaybeUninit::uninit(),
                    generation: 1,
                    next_free: next,
                    is_active: false,
                },
            );
        }

        Self {
            slots: slots_ptr_aligned,
            capacity: final_capacity,
            free_head: 0,
            active_count: 0,
            allocation_layout: None,
        }
    }

    /// Creates an arena that doubles geometrically on exhaustion. Handles keep
    /// stable indices because growth moves only the backing slot array while
    /// the arena is exclusively borrowed; no raw slot pointers are exported.
    pub fn new_growable(capacity: u32) -> Self {
        assert!(capacity > 0 && capacity <= 0x0100_0000);
        let layout =
            Layout::from_size_align(Self::required_bytes(capacity), mem::align_of::<Slot<T>>())
                .expect("invalid object arena layout");
        let ptr = unsafe { alloc(layout) } as *mut Slot<T>;
        if ptr.is_null() {
            panic!("failed to allocate object arena");
        }
        let mut arena = unsafe { Self::init(ptr, capacity) };
        arena.allocation_layout = Some(layout);
        arena
    }

    fn grow(&mut self) -> bool {
        let Some(old_layout) = self.allocation_layout else {
            return false;
        };
        if self.capacity >= 0x0100_0000 {
            return false;
        }
        let old_capacity = self.capacity;
        let new_capacity = old_capacity.saturating_mul(2).min(0x0100_0000);
        let new_layout = Layout::from_size_align(
            Self::required_bytes(new_capacity),
            mem::align_of::<Slot<T>>(),
        )
        .expect("invalid grown object arena layout");
        let new_slots = unsafe { alloc(new_layout) } as *mut Slot<T>;
        if new_slots.is_null() {
            return false;
        }

        unsafe {
            ptr::copy_nonoverlapping(self.slots, new_slots, old_capacity as usize);
            for index in old_capacity..new_capacity {
                let next = if index + 1 == new_capacity {
                    SENTINEL_END
                } else {
                    index + 1
                };
                ptr::write(
                    new_slots.add(index as usize),
                    Slot {
                        data: MaybeUninit::uninit(),
                        generation: 1,
                        next_free: next,
                        is_active: false,
                    },
                );
            }
            dealloc(self.slots as *mut u8, old_layout);
        }
        self.slots = new_slots;
        self.capacity = new_capacity;
        self.free_head = old_capacity;
        self.allocation_layout = Some(new_layout);
        true
    }
    /// Allocates a new object into the arena in strict $O(1)$ time.
    /// Returns a `TypedHandle` if space is available, or `None` on OOM.
    pub fn allocate(&mut self, object: T) -> Option<TypedHandle<T>> {
        if self.free_head == SENTINEL_END {
            if !self.grow() {
                return None;
            }
        }

        let index = self.free_head;
        unsafe {
            let slot_ptr = self.slots.add(index as usize);
            let slot = &mut *slot_ptr;

            // Advance the free-list head
            self.free_head = slot.next_free;

            // Write the object directly into the uninitialized memory
            slot.data.write(object);
            slot.is_active = true;
            self.active_count += 1;

            Some(TypedHandle::new(index, T::TYPE_ID, slot.generation))
        }
    }

    /// Resolves a handle into an immutable reference in $O(1)$ time.
    /// Validates the index, type ID, and generation tag automatically.
    #[inline(always)]
    pub fn get(&self, handle: TypedHandle<T>) -> Option<&T> {
        let index = handle.index();
        if index >= self.capacity {
            return None;
        }

        unsafe {
            let slot_ptr = self.slots.add(index as usize);

            // Defensive alignment check to guard against corrupted base pointers
            let required_align = mem::align_of::<Slot<T>>();
            if (slot_ptr as usize) % required_align != 0 {
                return None;
            }

            let slot = &*slot_ptr;
            // The Holy Trinity of Emuru Security: Active? Gen Match? Type Match?
            if slot.is_active
                && slot.generation == handle.generation()
                && T::TYPE_ID == handle.type_id()
            {
                Some(slot.data.assume_init_ref())
            } else {
                None
            }
        }
    }

    /// Resolves a handle into a mutable reference in $O(1)$ time.
    #[inline(always)]
    pub fn get_mut(&mut self, handle: TypedHandle<T>) -> Option<&mut T> {
        let index = handle.index();
        if index >= self.capacity {
            return None;
        }

        unsafe {
            let slot_ptr = self.slots.add(index as usize);

            // Defensive alignment check
            let required_align = mem::align_of::<Slot<T>>();
            if (slot_ptr as usize) % required_align != 0 {
                return None;
            }

            let slot = &mut *slot_ptr;

            if slot.is_active
                && slot.generation == handle.generation()
                && T::TYPE_ID == handle.type_id()
            {
                Some(slot.data.assume_init_mut())
            } else {
                None
            }
        }
    }

    /// Deterministically destroys and reclaims an object in $O(1)$ time.
    /// Triggers the `EmuruObject::destroy()` trait method before releasing memory.
    pub fn free(&mut self, handle: TypedHandle<T>) -> Result<(), &'static str> {
        let index = handle.index();
        if index >= self.capacity {
            return Err("Handle index out of bounds");
        }

        unsafe {
            let slot_ptr = self.slots.add(index as usize);

            // Defensive alignment and bounds check
            let required_align = mem::align_of::<Slot<T>>();
            if (slot_ptr as usize) % required_align != 0 {
                return Err("ObjectArena::free: Unaligned slot pointer detected");
            }

            let slot = &mut *slot_ptr;

            if !slot.is_active {
                return Err("Double free or stale handle detection");
            }

            // Validate generation matches the supplied handle
            if slot.generation != handle.generation() {
                return Err("Generation mismatch: This handle belongs to a destroyed object");
            }

            // Extra defensive check: ensure the handle type matches the arena's type id
            if T::TYPE_ID != handle.type_id() {
                return Err("Type mismatch: handle does not belong to this arena");
            }

            // 1. Invoke the deterministic destructor to release child objects/resources
            let obj = slot.data.assume_init_mut();
            obj.destroy();

            // 2. Drop the inner object to run Rust destructors cleanly
            slot.data.assume_init_drop();

            // 3. Mark inactive and increment the generation tag (wrapping safely)
            // This instantly invalidates every old handle pointing to this slot.
            slot.is_active = false;
            slot.generation = slot.generation.wrapping_add(1);
            slot.generation &= 0x00FF_FFFF;
            if slot.generation == 0 {
                slot.generation = 1; // 0 is semantically reserved
            }

            // 4. Push the slot back onto the front of the free-list
            slot.next_free = self.free_head;
            self.free_head = index;
            self.active_count -= 1;

            Ok(())
        }
    }

    /// Returns the current number of active objects in this arena.
    #[inline(always)]
    pub fn active_count(&self) -> u32 {
        self.active_count
    }

    /// Returns the maximum capacity of this arena.
    #[inline(always)]
    pub fn capacity(&self) -> u32 {
        self.capacity
    }

    /// Bypasses handle generation checks to retrieve a mutable reference to an object by its raw index.
    ///
    /// # Safety
    /// Caller must verify the index is valid and that accessing it does not cause aliasing.
    #[inline(always)]
    pub unsafe fn get_mut_by_index(&mut self, index: u32) -> Option<&mut T> {
        if index >= self.capacity {
            return None;
        }
        let slot_ptr = self.slots.add(index as usize);
        let required_align = mem::align_of::<Slot<T>>();
        if (slot_ptr as usize) % required_align != 0 {
            return None;
        }
        let slot = &mut *slot_ptr;
        if slot.is_active {
            Some(slot.data.assume_init_mut())
        } else {
            None
        }
    }

    /// Retrieves the generation tag of a slot by its raw index if it is active.
    #[inline(always)]
    pub fn get_generation_by_index(&self, index: u32) -> Option<u32> {
        if index >= self.capacity {
            return None;
        }
        unsafe {
            let slot_ptr = self.slots.add(index as usize);
            let required_align = mem::align_of::<Slot<T>>();
            if (slot_ptr as usize) % required_align != 0 {
                return None;
            }
            let slot = &*slot_ptr;
            if slot.is_active {
                Some(slot.generation)
            } else {
                None
            }
        }
    }
}

impl<T: EmuruObject> Drop for ObjectArena<T> {
    fn drop(&mut self) {
        unsafe {
            for index in 0..self.capacity {
                let slot = &mut *self.slots.add(index as usize);
                if slot.is_active {
                    let object = slot.data.assume_init_mut();
                    object.destroy();
                    slot.data.assume_init_drop();
                    slot.is_active = false;
                }
            }
            if let Some(layout) = self.allocation_layout {
                dealloc(self.slots as *mut u8, layout);
            }
        }
    }
}

/// A non-moving arena for long-lived concurrent kernel objects. Growth adds a
/// boxed chunk, so Task/context addresses remain stable across allocations.
pub struct ChunkedObjectArena<T: EmuruObject> {
    chunks: Vec<Box<[Slot<T>]>>,
    chunk_size: u32,
    capacity: u32,
    free_head: u32,
    active_count: u32,
}

unsafe impl<T: EmuruObject> Send for ChunkedObjectArena<T> {}
unsafe impl<T: EmuruObject> Sync for ChunkedObjectArena<T> {}

impl<T: EmuruObject> ChunkedObjectArena<T> {
    pub fn new(chunk_size: u32) -> Self {
        assert!(chunk_size > 0 && chunk_size <= 0x0100_0000);
        let mut arena = Self {
            chunks: Vec::new(),
            chunk_size,
            capacity: 0,
            free_head: SENTINEL_END,
            active_count: 0,
        };
        assert!(arena.add_chunk(), "failed to allocate initial object chunk");
        arena
    }

    fn add_chunk(&mut self) -> bool {
        if self.capacity >= 0x0100_0000
            || self.capacity.saturating_add(self.chunk_size) > 0x0100_0000
        {
            return false;
        }
        let start = self.capacity;
        let end = start + self.chunk_size;
        let mut slots = Vec::with_capacity(self.chunk_size as usize);
        for index in start..end {
            slots.push(Slot {
                data: MaybeUninit::uninit(),
                generation: 1,
                next_free: if index + 1 == end {
                    SENTINEL_END
                } else {
                    index + 1
                },
                is_active: false,
            });
        }
        self.chunks.push(slots.into_boxed_slice());
        self.capacity = end;
        self.free_head = start;
        true
    }

    #[inline]
    fn slot(&self, index: u32) -> Option<&Slot<T>> {
        if index >= self.capacity {
            return None;
        }
        self.chunks
            .get((index / self.chunk_size) as usize)
            .and_then(|chunk| chunk.get((index % self.chunk_size) as usize))
    }

    #[inline]
    fn slot_mut(&mut self, index: u32) -> Option<&mut Slot<T>> {
        if index >= self.capacity {
            return None;
        }
        self.chunks
            .get_mut((index / self.chunk_size) as usize)
            .and_then(|chunk| chunk.get_mut((index % self.chunk_size) as usize))
    }

    pub fn allocate(&mut self, object: T) -> Option<TypedHandle<T>> {
        if self.free_head == SENTINEL_END && !self.add_chunk() {
            return None;
        }
        let index = self.free_head;
        let (next_free, generation) = {
            let slot = self.slot_mut(index)?;
            let next_free = slot.next_free;
            let generation = slot.generation;
            slot.data.write(object);
            slot.is_active = true;
            (next_free, generation)
        };
        self.free_head = next_free;
        self.active_count += 1;
        Some(TypedHandle::new(index, T::TYPE_ID, generation))
    }

    #[inline]
    pub fn get(&self, handle: TypedHandle<T>) -> Option<&T> {
        let slot = self.slot(handle.index())?;
        if slot.is_active
            && slot.generation == handle.generation()
            && handle.type_id() == T::TYPE_ID
        {
            Some(unsafe { slot.data.assume_init_ref() })
        } else {
            None
        }
    }

    #[inline]
    pub fn get_mut(&mut self, handle: TypedHandle<T>) -> Option<&mut T> {
        let slot = self.slot_mut(handle.index())?;
        if slot.is_active
            && slot.generation == handle.generation()
            && handle.type_id() == T::TYPE_ID
        {
            Some(unsafe { slot.data.assume_init_mut() })
        } else {
            None
        }
    }

    pub fn free(&mut self, handle: TypedHandle<T>) -> Result<(), &'static str> {
        let old_free_head = self.free_head;
        let slot = self
            .slot_mut(handle.index())
            .ok_or("Handle index out of bounds")?;
        if !slot.is_active
            || slot.generation != handle.generation()
            || handle.type_id() != T::TYPE_ID
        {
            return Err("Invalid, stale, or mismatched object handle");
        }
        unsafe {
            slot.data.assume_init_mut().destroy();
            slot.data.assume_init_drop();
        }
        slot.is_active = false;
        slot.generation = slot.generation.wrapping_add(1) & 0x00ff_ffff;
        if slot.generation == 0 {
            slot.generation = 1;
        }
        slot.next_free = old_free_head;
        self.free_head = handle.index();
        self.active_count = self.active_count.saturating_sub(1);
        Ok(())
    }

    pub fn capacity(&self) -> u32 {
        self.capacity
    }
    pub fn active_count(&self) -> u32 {
        self.active_count
    }

    pub unsafe fn get_mut_by_index(&mut self, index: u32) -> Option<&mut T> {
        let slot = self.slot_mut(index)?;
        slot.is_active.then(|| slot.data.assume_init_mut())
    }

    pub fn get_generation_by_index(&self, index: u32) -> Option<u32> {
        let slot = self.slot(index)?;
        slot.is_active.then_some(slot.generation)
    }
}

impl<T: EmuruObject> Drop for ChunkedObjectArena<T> {
    fn drop(&mut self) {
        for chunk in self.chunks.iter_mut() {
            for slot in chunk.iter_mut().filter(|slot| slot.is_active) {
                unsafe {
                    slot.data.assume_init_mut().destroy();
                    slot.data.assume_init_drop();
                }
                slot.is_active = false;
            }
        }
    }
}

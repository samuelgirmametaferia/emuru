//! Lockless task-address registry with a lifecycle quiescence boundary.
//!
//! Task objects live in non-moving arena chunks. Lifecycle operations retain
//! the arena's exclusive lock, while dispatchers enter a shared hot section and
//! resolve generation-checked stable pointers. A writer announces itself and
//! waits for existing dispatchers before reallocating or reclaiming objects.

use crate::objects::{ChunkedObjectArena, EmuruHandle, Task};
use crate::sync::{disable_interrupts, restore_interrupts, IrqGuard, IrqSafeSpinlock};
use alloc::boxed::Box;
use alloc::vec::Vec;
use core::hint::spin_loop;
use core::ops::{Deref, DerefMut};
use core::ptr;
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU32, AtomicU64, Ordering};

use super::percpu::{self, MAX_CPUS};

const DIRECTORY_BITS: usize = 12;
const PAGE_BITS: usize = 12;
const DIRECTORY_ENTRIES: usize = 1 << DIRECTORY_BITS;
const PAGE_ENTRIES: usize = 1 << PAGE_BITS;
const PAGE_MASK: usize = PAGE_ENTRIES - 1;

struct RegistryEntry {
    handle: AtomicU64,
    pointer: AtomicPtr<Task>,
}

#[repr(align(64))]
struct HotReaderSlot {
    count: AtomicU32,
}

impl HotReaderSlot {
    const fn new() -> Self {
        Self {
            count: AtomicU32::new(0),
        }
    }
}

impl RegistryEntry {
    const fn new() -> Self {
        Self {
            handle: AtomicU64::new(EmuruHandle::INVALID.as_u64()),
            pointer: AtomicPtr::new(ptr::null_mut()),
        }
    }
}

pub struct TaskArenaLock {
    inner: IrqSafeSpinlock<Option<ChunkedObjectArena<Task>>>,
    writer_active: AtomicBool,
    hot_readers: [HotReaderSlot; MAX_CPUS],
    directory: [AtomicPtr<RegistryEntry>; DIRECTORY_ENTRIES],
}

unsafe impl Sync for TaskArenaLock {}

impl TaskArenaLock {
    pub const fn new() -> Self {
        Self {
            inner: IrqSafeSpinlock::new(None),
            writer_active: AtomicBool::new(false),
            hot_readers: [const { HotReaderSlot::new() }; MAX_CPUS],
            directory: [const { AtomicPtr::new(ptr::null_mut()) }; DIRECTORY_ENTRIES],
        }
    }

    pub fn lock(&self) -> TaskArenaGuard<'_> {
        let guard = self.inner.lock();
        self.writer_active.store(true, Ordering::SeqCst);
        while self
            .hot_readers
            .iter()
            .any(|reader| reader.count.load(Ordering::SeqCst) != 0)
        {
            spin_loop();
        }
        TaskArenaGuard {
            owner: self,
            guard: Some(guard),
        }
    }

    /// Enters the shared scheduler fast path. Local interrupts stay disabled so
    /// a lifecycle writer cannot preempt and wait on its own reader count.
    pub(crate) fn hot(&self) -> HotTaskGuard<'_> {
        let was_enabled = disable_interrupts();
        let cpu_id = percpu::try_cpu_id().unwrap_or(0).min(MAX_CPUS - 1);
        let reader = &self.hot_readers[cpu_id];
        loop {
            while self.writer_active.load(Ordering::SeqCst) {
                spin_loop();
            }
            reader.count.fetch_add(1, Ordering::SeqCst);
            if !self.writer_active.load(Ordering::SeqCst) {
                return HotTaskGuard {
                    owner: self,
                    cpu_id,
                    was_enabled,
                };
            }
            reader.count.fetch_sub(1, Ordering::SeqCst);
        }
    }

    /// Publishes a stable task address after arena allocation. Caller holds the
    /// exclusive arena guard, so directory creation requires no competing CAS.
    pub(crate) unsafe fn publish(&self, handle: EmuruHandle, task: *mut Task) {
        let Some(entry) = self.entry(handle.index() as usize, true) else {
            return;
        };
        (*entry).pointer.store(task, Ordering::Relaxed);
        (*entry).handle.store(handle.as_u64(), Ordering::Release);
    }

    /// Removes a task from hot lookup before its arena storage is reclaimed.
    pub(crate) unsafe fn unpublish(&self, handle: EmuruHandle) {
        let Some(entry) = self.entry(handle.index() as usize, false) else {
            return;
        };
        if (*entry).handle.load(Ordering::Acquire) == handle.as_u64() {
            (*entry)
                .handle
                .store(EmuruHandle::INVALID.as_u64(), Ordering::Release);
            (*entry).pointer.store(ptr::null_mut(), Ordering::Release);
        }
    }

    /// Clears published slots while retaining lazily allocated directory pages.
    /// Called only under the exclusive writer guard during runtime replacement.
    pub(crate) unsafe fn clear_registry(&self) {
        for page in &self.directory {
            let base = page.load(Ordering::Acquire);
            if base.is_null() {
                continue;
            }
            for offset in 0..PAGE_ENTRIES {
                let entry = &*base.add(offset);
                entry
                    .handle
                    .store(EmuruHandle::INVALID.as_u64(), Ordering::Relaxed);
                entry.pointer.store(ptr::null_mut(), Ordering::Relaxed);
            }
        }
    }

    unsafe fn entry(&self, index: usize, create: bool) -> Option<*mut RegistryEntry> {
        let directory_index = index >> PAGE_BITS;
        if directory_index >= DIRECTORY_ENTRIES {
            return None;
        }
        let page = &self.directory[directory_index];
        let mut base = page.load(Ordering::Acquire);
        if base.is_null() && create {
            let mut entries = Vec::with_capacity(PAGE_ENTRIES);
            for _ in 0..PAGE_ENTRIES {
                entries.push(RegistryEntry::new());
            }
            let allocation = entries.into_boxed_slice();
            base = Box::into_raw(allocation) as *mut RegistryEntry;
            page.store(base, Ordering::Release);
        }
        (!base.is_null()).then(|| base.add(index & PAGE_MASK))
    }

    unsafe fn resolve(&self, handle: EmuruHandle) -> Option<*mut Task> {
        let entry = self.entry(handle.index() as usize, false)?;
        if (*entry).handle.load(Ordering::Acquire) != handle.as_u64() {
            return None;
        }
        let task = (*entry).pointer.load(Ordering::Acquire);
        (!task.is_null()).then_some(task)
    }
}

pub struct TaskArenaGuard<'a> {
    owner: &'a TaskArenaLock,
    guard: Option<IrqGuard<'a, Option<ChunkedObjectArena<Task>>>>,
}

impl Deref for TaskArenaGuard<'_> {
    type Target = Option<ChunkedObjectArena<Task>>;

    fn deref(&self) -> &Self::Target {
        self.guard.as_ref().unwrap()
    }
}

impl DerefMut for TaskArenaGuard<'_> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.guard.as_mut().unwrap()
    }
}

impl Drop for TaskArenaGuard<'_> {
    fn drop(&mut self) {
        self.owner.writer_active.store(false, Ordering::SeqCst);
        self.guard.take();
    }
}

pub(crate) struct HotTaskGuard<'a> {
    owner: &'a TaskArenaLock,
    cpu_id: usize,
    was_enabled: bool,
}

impl HotTaskGuard<'_> {
    #[inline(always)]
    pub(crate) fn get(&self, handle: EmuruHandle) -> Option<&Task> {
        unsafe { self.owner.resolve(handle).map(|task| &*task) }
    }

    #[inline(always)]
    pub(crate) fn get_mut(&mut self, handle: EmuruHandle) -> Option<&mut Task> {
        unsafe { self.owner.resolve(handle).map(|task| &mut *task) }
    }
}

impl Drop for HotTaskGuard<'_> {
    fn drop(&mut self) {
        self.owner.hot_readers[self.cpu_id]
            .count
            .fetch_sub(1, Ordering::SeqCst);
        unsafe { restore_interrupts(self.was_enabled) };
    }
}

// src/scheduler/mutex.rs

use crate::objects::{EmuruHandle, TypedHandle};
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, Ordering};

/// A lightweight, generic spinlock-based Mutex for safe resource sharing
/// inside the kernel.
pub struct Mutex<T> {
    locked: AtomicBool,
    data: UnsafeCell<T>,
}

unsafe impl<T: Send> Send for Mutex<T> {}
unsafe impl<T: Send> Sync for Mutex<T> {}

impl<T> Mutex<T> {
    /// Creates a new Mutex wrapping the given data.
    pub const fn new(data: T) -> Self {
        Self {
            locked: AtomicBool::new(false),
            data: UnsafeCell::new(data),
        }
    }

    /// Acquires the lock, spinning until available, and returns a MutexGuard.
    pub fn lock(&self) -> MutexGuard<'_, T> {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            core::hint::spin_loop();
        }
        MutexGuard { mutex: self }
    }

    /// Tries to acquire the lock without spinning.
    pub fn try_lock(&self) -> Option<MutexGuard<'_, T>> {
        if self
            .locked
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_ok()
        {
            Some(MutexGuard { mutex: self })
        } else {
            None
        }
    }
}

/// An active guard representing owned access to the Mutex data.
pub struct MutexGuard<'a, T> {
    mutex: &'a Mutex<T>,
}

impl<T> core::ops::Deref for MutexGuard<'_, T> {
    type Target = T;
    #[inline(always)]
    fn deref(&self) -> &Self::Target {
        unsafe { &*self.mutex.data.get() }
    }
}

impl<T> core::ops::DerefMut for MutexGuard<'_, T> {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut Self::Target {
        unsafe { &mut *self.mutex.data.get() }
    }
}

impl<T> Drop for MutexGuard<'_, T> {
    #[inline(always)]
    fn drop(&mut self) {
        self.mutex.locked.store(false, Ordering::Release);
    }
}

/// A Mutex implementing the Priority Inheritance Protocol to prevent priority inversion.
pub struct PriorityMutex<T> {
    lock: Mutex<Option<EmuruHandle>>, // Tracks owner task handle
    waiters: Mutex<crate::scheduler::waitqueue::WaitQueue>,
    data: UnsafeCell<T>,
}

unsafe impl<T: Send> Send for PriorityMutex<T> {}
unsafe impl<T: Send> Sync for PriorityMutex<T> {}

impl<T> PriorityMutex<T> {
    /// Creates a new PriorityMutex.
    pub const fn new(data: T) -> Self {
        Self {
            lock: Mutex::new(None),
            waiters: Mutex::new(crate::scheduler::waitqueue::WaitQueue::new()),
            data: UnsafeCell::new(data),
        }
    }

    /// Acquires the lock, boosting the owner's priority to match the caller's priority if required.
    /// If the lock is owned, the task is blocked and un-scheduled until woken up.
    pub unsafe fn lock(&self, current_task_handle: EmuruHandle) -> PriorityMutexGuard<'_, T> {
        loop {
            let mut owner_guard = self.lock.lock();

            // 1. Fast path / Lock is unowned
            if owner_guard.is_none() {
                *owner_guard = Some(current_task_handle);
                return PriorityMutexGuard {
                    mutex: self,
                    task_h: current_task_handle,
                };
            }

            // 2. Already acquired via direct handoff during unlock wake-up
            let owner_h = owner_guard.unwrap();
            if owner_h == current_task_handle {
                return PriorityMutexGuard {
                    mutex: self,
                    task_h: current_task_handle,
                };
            }

            // 3. Check priority inheritance (lower numerical value = higher priority)
            let curr_prio = {
                let thread_slab_guard = crate::scheduler::THREAD_SLAB.lock();
                thread_slab_guard
                    .as_ref()
                    .and_then(|s| s.get(TypedHandle::from_raw_handle(current_task_handle)))
                    .map(|t| t.priority)
                    .unwrap_or(255)
            };

            let owner_prio = {
                let thread_slab_guard = crate::scheduler::THREAD_SLAB.lock();
                thread_slab_guard
                    .as_ref()
                    .and_then(|s| s.get(TypedHandle::from_raw_handle(owner_h)))
                    .map(|t| t.priority)
                    .unwrap_or(255)
            };

            if curr_prio < owner_prio {
                // Drop spinlock before triggering priority change to prevent deadlocks
                drop(owner_guard);
                let _ = crate::scheduler::set_priority(owner_h, curr_prio);

                owner_guard = self.lock.lock();
                // If the lock owner changed while dropped, loop back to re-evaluate
                if *owner_guard != Some(owner_h) {
                    continue;
                }
            }

            // 4. Enqueue current task into waiters and suspend execution
            let mut waiters_guard = self.waiters.lock();
            waiters_guard.enqueue(current_task_handle);
            drop(waiters_guard);
            drop(owner_guard);

            // Yield control back to the scheduler for the current CPU core
            let cpu_id = crate::scheduler::percpu::cpu_id();
            crate::scheduler::schedule(cpu_id);

            // When unblocked, restart loop to verify ownership
        }
    }

    /// Non-blocking attempt to acquire the lock, boosting the owner's priority if required.
    pub unsafe fn try_lock_with_inheritance(
        &self,
        current_task_handle: EmuruHandle,
    ) -> Option<PriorityMutexGuard<'_, T>> {
        let mut owner_guard = self.lock.lock();
        if owner_guard.is_none() {
            *owner_guard = Some(current_task_handle);
            return Some(PriorityMutexGuard {
                mutex: self,
                task_h: current_task_handle,
            });
        }

        let owner_h = owner_guard.unwrap();
        let curr_prio = {
            let thread_slab_guard = crate::scheduler::THREAD_SLAB.lock();
            thread_slab_guard
                .as_ref()
                .and_then(|s| s.get(TypedHandle::from_raw_handle(current_task_handle)))
                .map(|t| t.priority)
                .unwrap_or(255)
        };

        let owner_prio = {
            let thread_slab_guard = crate::scheduler::THREAD_SLAB.lock();
            thread_slab_guard
                .as_ref()
                .and_then(|s| s.get(TypedHandle::from_raw_handle(owner_h)))
                .map(|t| t.priority)
                .unwrap_or(255)
        };

        if curr_prio < owner_prio {
            drop(owner_guard);
            let _ = crate::scheduler::set_priority(owner_h, curr_prio);
        }

        None
    }

    /// Releases the lock and restores the owner's original priority.
    pub unsafe fn unlock(&self, current_task_handle: EmuruHandle) {
        let mut owner_guard = self.lock.lock();
        if *owner_guard == Some(current_task_handle) {
            // Restore owner's original priority if it was boosted
            let orig_prio_opt = {
                let thread_slab_guard = crate::scheduler::THREAD_SLAB.lock();
                if let Some(thread_slab) = thread_slab_guard.as_ref() {
                    if let Some(task) =
                        thread_slab.get(TypedHandle::from_raw_handle(current_task_handle))
                    {
                        let orig = task.original_priority;
                        let curr = task.priority;
                        if curr != orig {
                            Some(orig)
                        } else {
                            None
                        }
                    } else {
                        None
                    }
                } else {
                    None
                }
            };

            if let Some(orig) = orig_prio_opt {
                let _ = crate::scheduler::set_priority(current_task_handle, orig);
            }

            // Pop next waiter from the wait queue and transfer ownership directly
            let mut waiters_guard = self.waiters.lock();
            if let Some(next_waiter) = waiters_guard.dequeue() {
                *owner_guard = Some(next_waiter);
                crate::scheduler::enqueue(next_waiter);
            } else {
                *owner_guard = None;
            }
        }
    }
}

/// A guard representing active ownership of a PriorityMutex.
pub struct PriorityMutexGuard<'a, T> {
    mutex: &'a PriorityMutex<T>,
    task_h: EmuruHandle,
}

impl<T> core::ops::Deref for PriorityMutexGuard<'_, T> {
    type Target = T;
    #[inline(always)]
    fn deref(&self) -> &Self::Target {
        unsafe { &*self.mutex.data.get() }
    }
}

impl<T> core::ops::DerefMut for PriorityMutexGuard<'_, T> {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut Self::Target {
        unsafe { &mut *self.mutex.data.get() }
    }
}

impl<T> Drop for PriorityMutexGuard<'_, T> {
    #[inline(always)]
    fn drop(&mut self) {
        unsafe {
            self.mutex.unlock(self.task_h);
        }
    }
}

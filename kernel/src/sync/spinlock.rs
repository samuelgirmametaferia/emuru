// src/sync/spinlock.rs

use core::cell::UnsafeCell;
use core::hint::spin_loop;
use core::ops::{Deref, DerefMut};
use core::sync::atomic::{AtomicU32, Ordering};

use super::{disable_interrupts, restore_interrupts};

/// A raw spinlock providing mutual exclusion across CPU cores.
///
/// # Warning
/// Standard [`Spinlock`] does **not** disable local interrupts. If an interrupt fires on
/// the core holding this lock and the handler attempts to acquire the same lock, it will
/// cause an instant deadlock. Use [`IrqSafeSpinlock`] for scheduler and interrupt state.
pub struct Spinlock<T> {
    next_ticket: AtomicU32,
    serving: AtomicU32,
    data: UnsafeCell<T>,
}

unsafe impl<T: Send> Send for Spinlock<T> {}
unsafe impl<T: Send> Sync for Spinlock<T> {}

/// An RAII guard providing thread-safe mutable access to data protected by a [`Spinlock`].
pub struct SpinlockGuard<'a, T> {
    lock: &'a Spinlock<T>,
}

impl<T> Spinlock<T> {
    /// Creates a new unacquired Spinlock.
    pub const fn new(data: T) -> Self {
        Self {
            next_ticket: AtomicU32::new(0),
            serving: AtomicU32::new(0),
            data: UnsafeCell::new(data),
        }
    }

    /// Acquires the spinlock, spinning until the lock is obtained.
    pub fn lock(&self) -> SpinlockGuard<'_, T> {
        // Ticket locks provide bounded, FIFO acquisition. This prevents a busy
        // CPU from repeatedly reacquiring a hot kernel lock while remote/NUMA
        // CPUs starve.
        let ticket = self.next_ticket.fetch_add(1, Ordering::Relaxed);
        while self.serving.load(Ordering::Acquire) != ticket {
            spin_loop();
        }

        SpinlockGuard { lock: self }
    }

    /// Attempts to acquire the spinlock without blocking.
    pub fn try_lock(&self) -> Option<SpinlockGuard<'_, T>> {
        let serving = self.serving.load(Ordering::Acquire);
        if self.next_ticket.load(Ordering::Relaxed) != serving {
            return None;
        }
        if self
            .next_ticket
            .compare_exchange(
                serving,
                serving.wrapping_add(1),
                Ordering::Acquire,
                Ordering::Relaxed,
            )
            .is_ok()
        {
            Some(SpinlockGuard { lock: self })
        } else {
            None
        }
    }

    /// Releases the atomic spinlock.
    pub(crate) fn unlock(&self) {
        self.serving.fetch_add(1, Ordering::Release);
    }

    /// Returns a mutable reference to the underlying data.
    /// Safe because `&mut self` guarantees exclusive access at compile time.
    pub fn get_mut(&mut self) -> &mut T {
        self.data.get_mut()
    }
}

impl<'a, T> Deref for SpinlockGuard<'a, T> {
    type Target = T;

    #[inline(always)]
    fn deref(&self) -> &Self::Target {
        unsafe { &*self.lock.data.get() }
    }
}

impl<'a, T> DerefMut for SpinlockGuard<'a, T> {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut Self::Target {
        unsafe { &mut *self.lock.data.get() }
    }
}

impl<'a, T> Drop for SpinlockGuard<'a, T> {
    fn drop(&mut self) {
        self.lock.unlock();
    }
}

// ---------------------------------------------------------------------------
// IrqSafeSpinlock
// ---------------------------------------------------------------------------

/// An IRQ-safe spinlock that disables local interrupts (`cli`) before acquiring
/// the lock and restores previous interrupt flags upon drop.
pub struct IrqSafeSpinlock<T> {
    lock: Spinlock<T>,
}

unsafe impl<T: Send> Send for IrqSafeSpinlock<T> {}
unsafe impl<T: Send> Sync for IrqSafeSpinlock<T> {}

/// An RAII guard for an [`IrqSafeSpinlock`] that releases the lock and restores
/// CPU interrupt state when dropped.
pub struct IrqGuard<'a, T> {
    guard: Option<SpinlockGuard<'a, T>>,
    was_enabled: bool,
}

impl<T> IrqSafeSpinlock<T> {
    /// Creates a new unacquired IrqSafeSpinlock.
    pub const fn new(data: T) -> Self {
        Self {
            lock: Spinlock::new(data),
        }
    }

    /// Disables local CPU interrupts and acquires the spinlock.
    pub fn lock(&self) -> IrqGuard<'_, T> {
        let was_enabled = disable_interrupts();
        let guard = self.lock.lock();

        IrqGuard {
            guard: Some(guard),
            was_enabled,
        }
    }

    /// Attempts to disable local CPU interrupts and acquire the spinlock without blocking.
    /// Restores interrupt state immediately if lock acquisition fails.
    pub fn try_lock(&self) -> Option<IrqGuard<'_, T>> {
        let was_enabled = disable_interrupts();
        if let Some(guard) = self.lock.try_lock() {
            Some(IrqGuard {
                guard: Some(guard),
                was_enabled,
            })
        } else {
            unsafe {
                restore_interrupts(was_enabled);
            }
            None
        }
    }

    /// Returns a mutable reference to the underlying data.
    pub fn get_mut(&mut self) -> &mut T {
        self.lock.get_mut()
    }
}

impl<'a, T> Deref for IrqGuard<'a, T> {
    type Target = T;

    #[inline(always)]
    fn deref(&self) -> &Self::Target {
        self.guard.as_ref().unwrap()
    }
}

impl<'a, T> DerefMut for IrqGuard<'a, T> {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.guard.as_mut().unwrap()
    }
}

impl<'a, T> Drop for IrqGuard<'a, T> {
    fn drop(&mut self) {
        // 1. Explicitly drop the SpinlockGuard to release the lock while IRQs are still off
        self.guard.take();
        // 2. Restore previous CPU interrupt state
        unsafe {
            restore_interrupts(self.was_enabled);
        }
    }
}

//! Bounded interrupt delivery objects for isolated drivers.

use crate::objects::{AuthorityRecord, EmuruObject};
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};

pub const TYPE_ID_INTERRUPT: u16 = 0x0104;

pub struct InterruptObject {
    owner_driver: u64,
    vector: u8,
    pending: AtomicU32,
    delivered: AtomicU64,
    overflowed: AtomicU64,
    masked: AtomicBool,
    active: AtomicBool,
    authority: Option<AuthorityRecord>,
}

unsafe impl Send for InterruptObject {}
unsafe impl Sync for InterruptObject {}

impl core::fmt::Debug for InterruptObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("InterruptObject")
            .field("owner_driver", &self.owner_driver)
            .field("vector", &self.vector)
            .field("pending", &self.pending.load(Ordering::Acquire))
            .field("delivered", &self.delivered.load(Ordering::Acquire))
            .field("overflowed", &self.overflowed.load(Ordering::Acquire))
            .field("masked", &self.masked.load(Ordering::Acquire))
            .field("active", &self.active.load(Ordering::Acquire))
            .finish()
    }
}

impl InterruptObject {
    pub fn new(owner_driver: u64, vector: u8) -> Option<Self> {
        if owner_driver == 0 || !(48..128).contains(&vector) {
            return None;
        }
        Some(Self {
            owner_driver,
            vector,
            pending: AtomicU32::new(0),
            delivered: AtomicU64::new(0),
            overflowed: AtomicU64::new(0),
            masked: AtomicBool::new(true),
            active: AtomicBool::new(true),
            authority: None,
        })
    }

    pub const fn owner_driver(&self) -> u64 {
        self.owner_driver
    }
    pub const fn vector(&self) -> u8 {
        self.vector
    }

    pub fn install_authority(&mut self, authority: AuthorityRecord) -> Option<&AuthorityRecord> {
        if self.authority.is_some() {
            return None;
        }
        self.authority = Some(authority);
        self.authority.as_ref()
    }

    pub fn authority(&self) -> Option<&AuthorityRecord> {
        self.authority.as_ref()
    }

    /// IRQ-context fast path: bounded, allocation-free, and lock-free.
    pub fn signal(&self) {
        if !self.active.load(Ordering::Acquire) || self.masked.load(Ordering::Relaxed) {
            return;
        }
        self.delivered.fetch_add(1, Ordering::Relaxed);
        if self
            .pending
            .fetch_update(Ordering::Release, Ordering::Relaxed, |current| {
                (current != u32::MAX).then_some(current + 1)
            })
            .is_err()
        {
            self.overflowed.fetch_add(1, Ordering::Relaxed);
        }
    }

    pub fn poll(&self) -> (u32, u64) {
        let pending = self.pending.swap(0, Ordering::AcqRel);
        (pending, self.overflowed.load(Ordering::Acquire))
    }

    pub fn pending_count(&self) -> u32 {
        self.pending.load(Ordering::Acquire)
    }

    pub fn mask(&self) {
        self.masked.store(true, Ordering::Release);
    }
    pub fn unmask(&self) -> bool {
        if !self.active.load(Ordering::Acquire) {
            return false;
        }
        self.masked.store(false, Ordering::Release);
        true
    }

    pub fn retire(&self) {
        self.mask();
        self.active.store(false, Ordering::Release);
        if let Some(authority) = self.authority.as_ref() {
            authority.retire();
        }
    }
}

impl EmuruObject for InterruptObject {
    const TYPE_ID: u16 = TYPE_ID_INTERRUPT;
    fn destroy(&mut self) {
        self.retire();
    }
}

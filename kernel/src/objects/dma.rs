//! DMA authority objects.
//!
//! Drivers never receive a kernel virtual address. They can copy between their
//! private WASM memory and a kernel-owned DMA buffer, and receive only the
//! device-visible bus address required to program their device.

use crate::memory::{self, PhysAddr};
use crate::objects::{AuthorityRecord, EmuruHandle, EmuruObject};
use core::sync::atomic::{fence, AtomicBool, AtomicU64, AtomicU8, Ordering};

pub const TYPE_ID_DMA_DOMAIN: u16 = 0x0102;
pub const TYPE_ID_DMA_BUFFER: u16 = 0x0103;
pub const DMA_PAGE_SIZE: usize = 4096;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum DmaIsolation {
    /// The device address is translated and restricted by an IOMMU backend.
    IommuTranslated = 1,
    /// Identity DMA for explicitly trusted hardware during early bring-up.
    TrustedPhysical = 2,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum DmaDirection {
    ToDevice = 1,
    FromDevice = 2,
    Bidirectional = 3,
}

impl DmaDirection {
    pub const fn from_raw(raw: u64) -> Option<Self> {
        match raw {
            1 => Some(Self::ToDevice),
            2 => Some(Self::FromDevice),
            3 => Some(Self::Bidirectional),
            _ => None,
        }
    }

    pub const fn permits_cpu_write(self) -> bool {
        matches!(self, Self::ToDevice | Self::Bidirectional)
    }

    pub const fn permits_cpu_read(self) -> bool {
        matches!(self, Self::FromDevice | Self::Bidirectional)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum DmaOwnership {
    Cpu = 1,
    Device = 2,
    Released = 3,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DmaAccessError {
    Inactive,
    WrongDirection,
    DeviceOwned,
    OutOfRange,
}

pub struct DmaDomainObject {
    owner_driver: u64,
    max_buffer_bytes: u64,
    quota_bytes: u64,
    allocated_bytes: AtomicU64,
    address_bits: u8,
    isolation: DmaIsolation,
    active: AtomicBool,
    authority: Option<AuthorityRecord>,
}

unsafe impl Send for DmaDomainObject {}
unsafe impl Sync for DmaDomainObject {}

impl core::fmt::Debug for DmaDomainObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("DmaDomainObject")
            .field("owner_driver", &self.owner_driver)
            .field("max_buffer_bytes", &self.max_buffer_bytes)
            .field("quota_bytes", &self.quota_bytes)
            .field("allocated_bytes", &self.allocated_bytes())
            .field("address_bits", &self.address_bits)
            .field("isolation", &self.isolation)
            .field("active", &self.active.load(Ordering::Acquire))
            .finish()
    }
}

impl DmaDomainObject {
    pub fn new(
        owner_driver: u64,
        max_buffer_bytes: u64,
        quota_bytes: u64,
        address_bits: u8,
        isolation: DmaIsolation,
    ) -> Option<Self> {
        if owner_driver == 0
            || max_buffer_bytes == 0
            || quota_bytes < max_buffer_bytes
            || !(32..=64).contains(&address_bits)
        {
            return None;
        }
        Some(Self {
            owner_driver,
            max_buffer_bytes,
            quota_bytes,
            allocated_bytes: AtomicU64::new(0),
            address_bits,
            isolation,
            active: AtomicBool::new(true),
            authority: None,
        })
    }

    pub const fn owner_driver(&self) -> u64 {
        self.owner_driver
    }
    pub const fn address_bits(&self) -> u8 {
        self.address_bits
    }
    pub const fn isolation(&self) -> DmaIsolation {
        self.isolation
    }
    pub fn allocated_bytes(&self) -> u64 {
        self.allocated_bytes.load(Ordering::Acquire)
    }

    pub fn reserve(&self, bytes: u64) -> bool {
        if !self.active.load(Ordering::Acquire) || bytes == 0 || bytes > self.max_buffer_bytes {
            return false;
        }
        self.allocated_bytes
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
                current
                    .checked_add(bytes)
                    .filter(|next| *next <= self.quota_bytes)
            })
            .is_ok()
    }

    pub fn release(&self, bytes: u64) {
        let previous = self.allocated_bytes.fetch_sub(bytes, Ordering::AcqRel);
        debug_assert!(previous >= bytes);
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

    pub fn retire(&self) {
        self.active.store(false, Ordering::Release);
        if let Some(authority) = self.authority.as_ref() {
            authority.retire();
        }
    }
}

impl EmuruObject for DmaDomainObject {
    const TYPE_ID: u16 = TYPE_ID_DMA_DOMAIN;

    fn destroy(&mut self) {
        self.retire();
    }
}

pub struct DmaBufferObject {
    owner_driver: u64,
    domain: EmuruHandle,
    physical: PhysAddr,
    device_address: u64,
    requested_bytes: usize,
    allocated_bytes: usize,
    order: usize,
    direction: DmaDirection,
    ownership: AtomicU8,
    active: AtomicBool,
    authority: Option<AuthorityRecord>,
}

unsafe impl Send for DmaBufferObject {}
unsafe impl Sync for DmaBufferObject {}

impl core::fmt::Debug for DmaBufferObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("DmaBufferObject")
            .field("owner_driver", &self.owner_driver)
            .field("domain", &self.domain)
            .field("device_address", &self.device_address)
            .field("requested_bytes", &self.requested_bytes)
            .field("allocated_bytes", &self.allocated_bytes)
            .field("direction", &self.direction)
            .field("ownership", &self.ownership())
            .finish()
    }
}

impl DmaBufferObject {
    #[allow(clippy::too_many_arguments)]
    pub fn new(
        owner_driver: u64,
        domain: EmuruHandle,
        physical: PhysAddr,
        device_address: u64,
        requested_bytes: usize,
        allocated_bytes: usize,
        order: usize,
        direction: DmaDirection,
    ) -> Self {
        Self {
            owner_driver,
            domain,
            physical,
            device_address,
            requested_bytes,
            allocated_bytes,
            order,
            direction,
            ownership: AtomicU8::new(DmaOwnership::Cpu as u8),
            active: AtomicBool::new(true),
            authority: None,
        }
    }

    pub const fn owner_driver(&self) -> u64 {
        self.owner_driver
    }
    pub const fn domain(&self) -> EmuruHandle {
        self.domain
    }
    pub const fn device_address(&self) -> u64 {
        self.device_address
    }
    pub const fn requested_bytes(&self) -> usize {
        self.requested_bytes
    }
    pub const fn allocated_bytes(&self) -> usize {
        self.allocated_bytes
    }
    pub const fn direction(&self) -> DmaDirection {
        self.direction
    }

    pub fn ownership(&self) -> DmaOwnership {
        match self.ownership.load(Ordering::Acquire) {
            1 => DmaOwnership::Cpu,
            2 => DmaOwnership::Device,
            _ => DmaOwnership::Released,
        }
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

    fn checked_range(
        &self,
        offset: usize,
        length: usize,
    ) -> Result<core::ops::Range<usize>, DmaAccessError> {
        if !self.active.load(Ordering::Acquire) {
            return Err(DmaAccessError::Inactive);
        }
        let end = offset
            .checked_add(length)
            .ok_or(DmaAccessError::OutOfRange)?;
        if length == 0 || end > self.requested_bytes {
            return Err(DmaAccessError::OutOfRange);
        }
        Ok(offset..end)
    }

    fn kernel_base(&self) -> *mut u8 {
        (self.physical.as_u64() + memory::vmm::get_hhdm_offset()) as *mut u8
    }

    pub fn write_from(&self, offset: usize, source: &[u8]) -> Result<(), DmaAccessError> {
        if !self.direction.permits_cpu_write() {
            return Err(DmaAccessError::WrongDirection);
        }
        if self.ownership() != DmaOwnership::Cpu {
            return Err(DmaAccessError::DeviceOwned);
        }
        let range = self.checked_range(offset, source.len())?;
        unsafe {
            core::ptr::copy_nonoverlapping(
                source.as_ptr(),
                self.kernel_base().add(range.start),
                source.len(),
            );
        }
        Ok(())
    }

    pub fn read_into(&self, offset: usize, destination: &mut [u8]) -> Result<(), DmaAccessError> {
        if !self.direction.permits_cpu_read() {
            return Err(DmaAccessError::WrongDirection);
        }
        if self.ownership() != DmaOwnership::Cpu {
            return Err(DmaAccessError::DeviceOwned);
        }
        let range = self.checked_range(offset, destination.len())?;
        unsafe {
            core::ptr::copy_nonoverlapping(
                self.kernel_base().add(range.start),
                destination.as_mut_ptr(),
                destination.len(),
            );
        }
        Ok(())
    }

    pub fn sync_for_device(&self) -> bool {
        if !self.active.load(Ordering::Acquire) {
            return false;
        }
        fence(Ordering::SeqCst);
        self.ownership
            .compare_exchange(
                DmaOwnership::Cpu as u8,
                DmaOwnership::Device as u8,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_ok()
    }

    pub fn sync_for_cpu(&self) -> bool {
        if !self.active.load(Ordering::Acquire) {
            return false;
        }
        let changed = self
            .ownership
            .compare_exchange(
                DmaOwnership::Device as u8,
                DmaOwnership::Cpu as u8,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_ok();
        if changed {
            fence(Ordering::SeqCst);
        }
        changed
    }

    pub fn can_release(&self) -> bool {
        self.ownership() == DmaOwnership::Cpu
    }

    pub fn retire(&self) {
        self.active.store(false, Ordering::Release);
        self.ownership
            .store(DmaOwnership::Released as u8, Ordering::Release);
        if let Some(authority) = self.authority.as_ref() {
            authority.retire();
        }
    }
}

impl EmuruObject for DmaBufferObject {
    const TYPE_ID: u16 = TYPE_ID_DMA_BUFFER;

    fn destroy(&mut self) {
        self.retire();
        unsafe {
            core::ptr::write_bytes(self.kernel_base(), 0, self.allocated_bytes);
            memory::pmm::free_frame(self.physical, self.order);
        }
        self.device_address = 0;
        self.requested_bytes = 0;
        self.allocated_bytes = 0;
    }
}

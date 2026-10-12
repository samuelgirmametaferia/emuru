//! Pluggable IOMMU backend boundary.
//!
//! Architecture-specific VT-d/AMD-Vi code installs one backend during boot.
//! Until then, translated domains fail closed; callers must explicitly opt into
//! the unsafe trusted-physical bring-up path.

use crate::memory::PhysAddr;
use crate::sync::Spinlock;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IommuError {
    Unavailable,
    AlreadyInstalled,
    MapFailed,
    UnmapFailed,
    AttachFailed,
    DetachFailed,
}

pub struct IommuBackend {
    context: *mut (),
    map_fn: unsafe fn(*mut (), u64, PhysAddr, usize) -> Result<u64, IommuError>,
    map_mmio_fn: unsafe fn(*mut (), u64, u64, usize) -> Result<u64, IommuError>,
    unmap_fn: unsafe fn(*mut (), u64, u64, usize) -> Result<(), IommuError>,
    attach_fn: unsafe fn(*mut (), u64, u32) -> Result<(), IommuError>,
    detach_fn: unsafe fn(*mut (), u64, u32) -> Result<(), IommuError>,
}

unsafe impl Send for IommuBackend {}
unsafe impl Sync for IommuBackend {}

impl IommuBackend {
    pub const unsafe fn new(
        context: *mut (),
        map_fn: unsafe fn(*mut (), u64, PhysAddr, usize) -> Result<u64, IommuError>,
        map_mmio_fn: unsafe fn(*mut (), u64, u64, usize) -> Result<u64, IommuError>,
        unmap_fn: unsafe fn(*mut (), u64, u64, usize) -> Result<(), IommuError>,
        attach_fn: unsafe fn(*mut (), u64, u32) -> Result<(), IommuError>,
        detach_fn: unsafe fn(*mut (), u64, u32) -> Result<(), IommuError>,
    ) -> Self {
        Self {
            context,
            map_fn,
            map_mmio_fn,
            unmap_fn,
            attach_fn,
            detach_fn,
        }
    }
}

static BACKEND: Spinlock<Option<&'static IommuBackend>> = Spinlock::new(None);

/// Installs the platform backend exactly once before driver domains are created.
pub unsafe fn install(backend: &'static IommuBackend) -> Result<(), IommuError> {
    let mut slot = BACKEND.lock();
    if slot.is_some() {
        return Err(IommuError::AlreadyInstalled);
    }
    *slot = Some(backend);
    Ok(())
}

pub fn available() -> bool {
    BACKEND.lock().is_some()
}

pub(crate) fn map(domain_id: u64, physical: PhysAddr, length: usize) -> Result<u64, IommuError> {
    let backend = *BACKEND.lock();
    let backend = backend.ok_or(IommuError::Unavailable)?;
    unsafe { (backend.map_fn)(backend.context, domain_id, physical, length) }
}

pub(crate) fn unmap(domain_id: u64, device_address: u64, length: usize) -> Result<(), IommuError> {
    let backend = *BACKEND.lock();
    let backend = backend.ok_or(IommuError::Unavailable)?;
    unsafe { (backend.unmap_fn)(backend.context, domain_id, device_address, length) }
}

pub(crate) fn map_mmio(
    domain_id: u64,
    physical_address: u64,
    length: usize,
) -> Result<u64, IommuError> {
    let backend = *BACKEND.lock();
    let backend = backend.ok_or(IommuError::Unavailable)?;
    unsafe { (backend.map_mmio_fn)(backend.context, domain_id, physical_address, length) }
}

pub(crate) fn attach_endpoint(domain_id: u64, endpoint: u32) -> Result<(), IommuError> {
    let backend = *BACKEND.lock();
    let backend = backend.ok_or(IommuError::Unavailable)?;
    unsafe { (backend.attach_fn)(backend.context, domain_id, endpoint) }
}

pub(crate) fn detach_endpoint(domain_id: u64, endpoint: u32) -> Result<(), IommuError> {
    let backend = *BACKEND.lock();
    let backend = backend.ok_or(IommuError::Unavailable)?;
    unsafe { (backend.detach_fn)(backend.context, domain_id, endpoint) }
}

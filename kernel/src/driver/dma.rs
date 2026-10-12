use super::{iommu, DriverError};
use crate::memory;
use crate::objects::{
    AuthorityRecord, CapabilitySpace, CapabilityToken, ChunkedObjectArena, DmaAccessError,
    DmaBufferObject, DmaDirection, DmaDomainObject, DmaIsolation, EmuruHandle, PolicyId,
    PrincipalId, Rights, TypedHandle,
};
use crate::sync::Spinlock;

const DOMAIN_POLICY: u64 = 0x4452_5644_4d41_444f;
const BUFFER_POLICY: u64 = 0x4452_5644_4d41_4255;
const MAX_DMA_ALLOCATION: usize = 64 * 1024 * 1024;

static DOMAINS: Spinlock<Option<ChunkedObjectArena<DmaDomainObject>>> = Spinlock::new(None);
static BUFFERS: Spinlock<Option<ChunkedObjectArena<DmaBufferObject>>> = Spinlock::new(None);

#[derive(Debug, Clone, Copy)]
pub struct DmaDomainGrant {
    pub handle: TypedHandle<DmaDomainObject>,
    pub capability: CapabilityToken,
}

#[derive(Debug, Clone, Copy)]
pub struct DmaBufferGrant {
    pub handle: TypedHandle<DmaBufferObject>,
    pub capability: CapabilityToken,
    pub device_address: u64,
    pub length: usize,
}

pub fn init() {
    let mut domains = DOMAINS.lock();
    if domains.is_none() {
        *domains = Some(ChunkedObjectArena::new(16));
    }
    drop(domains);
    let mut buffers = BUFFERS.lock();
    if buffers.is_none() {
        *buffers = Some(ChunkedObjectArena::new(32));
    }
}

pub(crate) unsafe fn register_domain(
    capabilities: &CapabilitySpace<'static>,
    principal: PrincipalId,
    driver_id: u64,
    max_buffer_bytes: u64,
    quota_bytes: u64,
    address_bits: u8,
    isolation: DmaIsolation,
    rights: Rights,
) -> Result<DmaDomainGrant, DriverError> {
    if isolation == DmaIsolation::IommuTranslated && !iommu::available() {
        return Err(DriverError::IommuUnavailable);
    }
    init();
    let domain = DmaDomainObject::new(
        driver_id,
        max_buffer_bytes,
        quota_bytes,
        address_bits,
        isolation,
    )
    .ok_or(DriverError::InvalidConfiguration)?;
    let handle = DOMAINS
        .lock()
        .as_mut()
        .unwrap()
        .allocate(domain)
        .ok_or(DriverError::ArenaExhausted)?;

    let authority_ptr = {
        let mut domains = DOMAINS.lock();
        let domain = domains.as_mut().unwrap().get_mut(handle).unwrap();
        let policy = PolicyId::new(DOMAIN_POLICY).unwrap();
        domain
            .install_authority(AuthorityRecord::new(handle.as_raw(), policy, 1).unwrap())
            .unwrap() as *const AuthorityRecord
    };
    let authority: &'static AuthorityRecord = &*authority_ptr;
    let capability = match capabilities.issue_bootstrap(principal, rights, driver_id, authority) {
        Ok(token) => token,
        Err(_) => {
            DOMAINS.lock().as_mut().unwrap().free(handle).ok();
            return Err(DriverError::CapabilityFailure);
        }
    };
    Ok(DmaDomainGrant { handle, capability })
}

fn allocation_layout(length: usize) -> Option<(usize, usize)> {
    if length == 0 || length > MAX_DMA_ALLOCATION {
        return None;
    }
    let pages = length.checked_add(4095)? / 4096;
    let frames = pages.checked_next_power_of_two()?;
    let order = frames.trailing_zeros() as usize;
    Some((order, frames * 4096))
}

pub(crate) unsafe fn allocate_buffer(
    domain_handle: EmuruHandle,
    capabilities: &CapabilitySpace<'static>,
    principal: PrincipalId,
    driver_id: u64,
    length: usize,
    direction: DmaDirection,
    rights: Rights,
) -> Result<DmaBufferGrant, DriverError> {
    let typed_domain = TypedHandle::<DmaDomainObject>::from_raw_handle(domain_handle);
    let (address_bits, isolation, allocated_bytes) = {
        let domains = DOMAINS.lock();
        let domain = domains
            .as_ref()
            .and_then(|arena| arena.get(typed_domain))
            .ok_or(DriverError::InvalidDevice)?;
        if domain.owner_driver() != driver_id {
            return Err(DriverError::CapabilityFailure);
        }
        let (_, allocated) = allocation_layout(length).ok_or(DriverError::InvalidConfiguration)?;
        if !domain.reserve(allocated as u64) {
            return Err(DriverError::QuotaExceeded);
        }
        (domain.address_bits(), domain.isolation(), allocated)
    };
    let (order, _) = allocation_layout(length).unwrap();
    let physical_limit = if address_bits == 64 {
        None
    } else {
        Some(1u64 << address_bits)
    };
    let physical = match physical_limit {
        Some(limit) => memory::pmm::allocate_frame_below(order, limit),
        None => memory::pmm::allocate_frame(order),
    };
    let Some(physical) = physical else {
        DOMAINS
            .lock()
            .as_ref()
            .unwrap()
            .get(typed_domain)
            .unwrap()
            .release(allocated_bytes as u64);
        return Err(DriverError::OutOfMemory);
    };
    let kernel = (physical.as_u64() + memory::vmm::get_hhdm_offset()) as *mut u8;
    core::ptr::write_bytes(kernel, 0, allocated_bytes);

    let device_address = match isolation {
        DmaIsolation::IommuTranslated => {
            match iommu::map(domain_handle.as_u64(), physical, allocated_bytes) {
                Ok(address) => address,
                Err(_) => {
                    memory::pmm::free_frame(physical, order);
                    DOMAINS
                        .lock()
                        .as_ref()
                        .unwrap()
                        .get(typed_domain)
                        .unwrap()
                        .release(allocated_bytes as u64);
                    return Err(DriverError::IommuFailure);
                }
            }
        }
        DmaIsolation::TrustedPhysical => physical.as_u64(),
    };
    if address_bits < 64
        && device_address
            .checked_add(allocated_bytes as u64)
            .is_none_or(|end| end > (1u64 << address_bits))
    {
        if isolation == DmaIsolation::IommuTranslated {
            iommu::unmap(domain_handle.as_u64(), device_address, allocated_bytes).ok();
        }
        memory::pmm::free_frame(physical, order);
        DOMAINS
            .lock()
            .as_ref()
            .unwrap()
            .get(typed_domain)
            .unwrap()
            .release(allocated_bytes as u64);
        return Err(DriverError::IommuFailure);
    }

    let object = DmaBufferObject::new(
        driver_id,
        domain_handle,
        physical,
        device_address,
        length,
        allocated_bytes,
        order,
        direction,
    );
    let handle = match BUFFERS.lock().as_mut().unwrap().allocate(object) {
        Some(handle) => handle,
        None => {
            if isolation == DmaIsolation::IommuTranslated {
                iommu::unmap(domain_handle.as_u64(), device_address, allocated_bytes).ok();
            }
            memory::pmm::free_frame(physical, order);
            DOMAINS
                .lock()
                .as_ref()
                .unwrap()
                .get(typed_domain)
                .unwrap()
                .release(allocated_bytes as u64);
            return Err(DriverError::ArenaExhausted);
        }
    };
    let authority_ptr = {
        let mut buffers = BUFFERS.lock();
        let buffer = buffers.as_mut().unwrap().get_mut(handle).unwrap();
        let policy = PolicyId::new(BUFFER_POLICY).unwrap();
        buffer
            .install_authority(AuthorityRecord::new(handle.as_raw(), policy, 1).unwrap())
            .unwrap() as *const AuthorityRecord
    };
    let authority: &'static AuthorityRecord = &*authority_ptr;
    let capability = match capabilities.issue_bootstrap(principal, rights, driver_id, authority) {
        Ok(token) => token,
        Err(_) => {
            let mut buffers = BUFFERS.lock();
            let buffer = buffers.as_ref().unwrap().get(handle).unwrap();
            buffer.retire();
            if isolation == DmaIsolation::IommuTranslated {
                iommu::unmap(domain_handle.as_u64(), device_address, allocated_bytes).ok();
            }
            buffers.as_mut().unwrap().free(handle).ok();
            DOMAINS
                .lock()
                .as_ref()
                .unwrap()
                .get(typed_domain)
                .unwrap()
                .release(allocated_bytes as u64);
            return Err(DriverError::CapabilityFailure);
        }
    };
    Ok(DmaBufferGrant {
        handle,
        capability,
        device_address,
        length,
    })
}

pub(crate) fn write(object: EmuruHandle, offset: u64, source: &[u8]) -> Result<(), DmaAccessError> {
    let Ok(offset) = usize::try_from(offset) else {
        return Err(DmaAccessError::OutOfRange);
    };
    BUFFERS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .ok_or(DmaAccessError::Inactive)?
        .write_from(offset, source)
}

pub(crate) fn read(
    object: EmuruHandle,
    offset: u64,
    destination: &mut [u8],
) -> Result<(), DmaAccessError> {
    let Ok(offset) = usize::try_from(offset) else {
        return Err(DmaAccessError::OutOfRange);
    };
    BUFFERS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .ok_or(DmaAccessError::Inactive)?
        .read_into(offset, destination)
}

pub(crate) fn sync_for_device(object: EmuruHandle) -> bool {
    BUFFERS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(DmaBufferObject::sync_for_device)
}

pub(crate) fn sync_for_cpu(object: EmuruHandle) -> bool {
    BUFFERS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(DmaBufferObject::sync_for_cpu)
}

pub(crate) fn info(object: EmuruHandle) -> Option<(u64, usize, DmaDirection)> {
    let buffers = BUFFERS.lock();
    let buffer = buffers
        .as_ref()?
        .get(TypedHandle::from_raw_handle(object))?;
    Some((
        buffer.device_address(),
        buffer.requested_bytes(),
        buffer.direction(),
    ))
}

pub(crate) fn release_buffer(
    object: EmuruHandle,
    token: CapabilityToken,
    capabilities: &CapabilitySpace<'static>,
) -> Result<(), DriverError> {
    let handle = TypedHandle::<DmaBufferObject>::from_raw_handle(object);
    let (domain_handle, allocated, isolation, device_address) = {
        let buffers = BUFFERS.lock();
        let buffer = buffers
            .as_ref()
            .and_then(|arena| arena.get(handle))
            .ok_or(DriverError::InvalidDevice)?;
        if !buffer.can_release() {
            return Err(DriverError::DeviceBusy);
        }
        let domain_handle = buffer.domain();
        let domains = DOMAINS.lock();
        let domain = domains
            .as_ref()
            .and_then(|arena| arena.get(TypedHandle::from_raw_handle(domain_handle)))
            .ok_or(DriverError::InvalidDevice)?;
        (
            domain_handle,
            buffer.allocated_bytes(),
            domain.isolation(),
            buffer.device_address(),
        )
    };
    if isolation == DmaIsolation::IommuTranslated {
        iommu::unmap(domain_handle.as_u64(), device_address, allocated)
            .map_err(|_| DriverError::IommuFailure)?;
    }
    {
        let buffers = BUFFERS.lock();
        buffers.as_ref().unwrap().get(handle).unwrap().retire();
    }
    capabilities
        .close(token)
        .map_err(|_| DriverError::CapabilityFailure)?;
    BUFFERS
        .lock()
        .as_mut()
        .unwrap()
        .free(handle)
        .map_err(|_| DriverError::InvalidDevice)?;
    DOMAINS
        .lock()
        .as_ref()
        .unwrap()
        .get(TypedHandle::from_raw_handle(domain_handle))
        .unwrap()
        .release(allocated as u64);
    Ok(())
}

pub(crate) fn release_domain(
    object: EmuruHandle,
    token: CapabilityToken,
    capabilities: &CapabilitySpace<'static>,
) -> Result<(), DriverError> {
    let handle = TypedHandle::<DmaDomainObject>::from_raw_handle(object);
    {
        let domains = DOMAINS.lock();
        let domain = domains
            .as_ref()
            .and_then(|arena| arena.get(handle))
            .ok_or(DriverError::InvalidDevice)?;
        if domain.allocated_bytes() != 0 {
            return Err(DriverError::DeviceBusy);
        }
        domain.retire();
    }
    capabilities
        .close(token)
        .map_err(|_| DriverError::CapabilityFailure)?;
    DOMAINS
        .lock()
        .as_mut()
        .unwrap()
        .free(handle)
        .map_err(|_| DriverError::InvalidDevice)
}

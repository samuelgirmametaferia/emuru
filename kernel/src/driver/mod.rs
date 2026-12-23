//! Emuru ring-0 WASM Driver Kit.
//!
//! WASM is used as a checked instruction format, not as a privilege boundary by
//! itself. Isolation comes from private linear memory, ahead-of-time validation,
//! bounded interpretation, capability checks, and typed device objects.

pub mod dma;
pub mod e1000;
pub mod iommu;
pub mod irq;
pub mod kit;
pub mod nic;
pub mod pci;
pub mod svga;
mod tests;
pub mod virtio_gpu;
pub mod virtio_input;
pub mod virtio_iommu;
pub mod virtio_net;
pub mod wasm;

pub use tests::run as run_self_tests;

use crate::objects::{
    AuthorityRecord, CapabilityToken, ChunkedObjectArena, DeviceState, DmaIsolation, DriverObject,
    DriverState, EmuruHandle, IoPortDevice, MmioDevice, PolicyId, PrincipalId, Rights, TypedHandle,
    TYPE_ID_CONSOLE, TYPE_ID_SYSTEM_CLOCK,
};
use crate::sync::Spinlock;
use alloc::boxed::Box;
use alloc::sync::Arc;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};

pub const DEFAULT_DRIVER_CAPACITY: u32 = 64;
pub const DEFAULT_DRIVER_MEMORY_PAGES: u32 = 16; // 1 MiB
pub const DEFAULT_DRIVER_FUEL: u64 = 100_000;

// Driver management is never called from an interrupt handler. Keeping these
// locks IRQ-enabled is essential: interpreted code is fuel-bounded, but a
// legitimate driver invocation can still be much longer than an IRQ-safe
// critical section should ever be.
static DRIVERS: Spinlock<Option<ChunkedObjectArena<DriverObject>>> = Spinlock::new(None);
static IO_PORTS: Spinlock<Option<ChunkedObjectArena<IoPortDevice>>> = Spinlock::new(None);
static MMIO_DEVICES: Spinlock<Option<ChunkedObjectArena<MmioDevice>>> = Spinlock::new(None);
static NEXT_DRIVER_ID: AtomicU64 = AtomicU64::new(1);
static CONSOLE_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());
static CLOCK_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

#[derive(Debug, Clone, Copy)]
pub struct CreatedDriver {
    pub handle: TypedHandle<DriverObject>,
    pub id: u64,
    pub principal: PrincipalId,
    pub console: CapabilityToken,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DriverError {
    Wasm(wasm::WasmError),
    ArenaExhausted,
    InvalidDriver,
    DriverBusy,
    DeviceBusy,
    InvalidDevice,
    InvalidConfiguration,
    QuotaExceeded,
    OutOfMemory,
    IommuUnavailable,
    IommuFailure,
    MemoryOutOfBounds,
    CapabilityFailure,
}

impl From<wasm::WasmError> for DriverError {
    fn from(value: wasm::WasmError) -> Self {
        Self::Wasm(value)
    }
}

pub fn init() {
    let mut drivers = DRIVERS.lock();
    if drivers.is_none() {
        *drivers = Some(ChunkedObjectArena::new(16));
    }
    drop(drivers);
    let mut ports = IO_PORTS.lock();
    if ports.is_none() {
        *ports = Some(ChunkedObjectArena::new(16));
    }
    drop(ports);
    let mut mmio = MMIO_DEVICES.lock();
    if mmio.is_none() {
        *mmio = Some(ChunkedObjectArena::new(16));
    }
    drop(mmio);
}

fn console_authority() -> &'static AuthorityRecord {
    let existing = CONSOLE_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_CONSOLE, 1);
    let policy = PolicyId::new(0x4452_5643_4f4e_534f).unwrap();
    let candidate = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match CONSOLE_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        candidate,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*candidate },
        Err(winner) => {
            unsafe {
                drop(Box::from_raw(candidate));
            }
            unsafe { &*winner }
        }
    }
}

fn clock_authority() -> &'static AuthorityRecord {
    let existing = CLOCK_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_SYSTEM_CLOCK, 1);
    let policy = PolicyId::new(0x4452_5643_4c4f_434b).unwrap();
    let candidate = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match CLOCK_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        candidate,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*candidate },
        Err(winner) => {
            unsafe { drop(Box::from_raw(candidate)) };
            unsafe { &*winner }
        }
    }
}

/// Where a system driver finds the capabilities its index line declared:
/// "EDRV", u32 version 1, then u64 tokens console, ports, clock (0 = not
/// granted). Below 1024, which wasm-ld leaves unused.
pub const DRIVER_GRANTS_ADDRESS: usize = 512;

/// What one driver index line asks for, beyond the console every driver gets:
///   /system/drivers/NAME.wasm [ports=BASE:COUNT] [clock]
struct DriverGrants {
    ports: Option<(u16, u16)>,
    clock: bool,
}

fn parse_number(text: &str) -> Option<u32> {
    match text.strip_prefix("0x") {
        Some(hex) => u32::from_str_radix(hex, 16).ok(),
        None => text.parse().ok(),
    }
}

fn parse_grants(words: core::str::SplitAsciiWhitespace<'_>) -> Result<DriverGrants, &'static str> {
    let mut grants = DriverGrants {
        ports: None,
        clock: false,
    };
    for word in words {
        if word == "clock" {
            grants.clock = true;
        } else if let Some(spec) = word.strip_prefix("ports=") {
            let (base, count) = spec.split_once(':').ok_or("driver: ports=BASE:COUNT")?;
            let base = parse_number(base)
                .filter(|v| *v <= 0xffff)
                .ok_or("driver: bad port base")?;
            let count = parse_number(count)
                .filter(|v| *v >= 1 && *v <= 16)
                .ok_or("driver: 1-16 ports")?;
            grants.ports = Some((base as u16, count as u16));
        } else {
            return Err("driver: unknown grant in index");
        }
    }
    Ok(grants)
}

pub unsafe fn create(
    wasm: &[u8],
    memory_page_limit: u32,
    capability_capacity: u32,
) -> Result<CreatedDriver, DriverError> {
    init();
    let id = NEXT_DRIVER_ID.fetch_add(1, Ordering::Relaxed);
    let principal =
        PrincipalId::new(0x2000_0000_0000_0000 | id).ok_or(DriverError::CapabilityFailure)?;
    let object = DriverObject::new(id, principal, capability_capacity, wasm, memory_page_limit)?;
    let handle = DRIVERS
        .lock()
        .as_mut()
        .unwrap()
        .allocate(object)
        .ok_or(DriverError::ArenaExhausted)?;
    let console = {
        let mut drivers = DRIVERS.lock();
        let driver = drivers.as_mut().unwrap().get_mut(handle).unwrap();
        driver
            .capabilities
            .issue_bootstrap(
                principal,
                Rights::from_bits(kit::RIGHT_CONSOLE_WRITE),
                id,
                console_authority(),
            )
            .map_err(|_| DriverError::CapabilityFailure)?
    };
    Ok(CreatedDriver {
        handle,
        id,
        principal,
        console,
    })
}

/// Loads a system driver from the protected ObjectFS namespace. The module is
/// validated into private linear memory before it receives a driver-kit
/// capability, and execution is fuel-bounded by `run`.
pub unsafe fn load_system_driver(line: &str) -> Result<i32, &'static str> {
    let mut words = line.split_ascii_whitespace();
    let path = words.next().ok_or("driver: empty index line")?;
    let grants = parse_grants(words)?;
    let wasm = crate::storage::runtime::read(path).map_err(|_| "driver: protected read failed")?;
    let created = match create(&wasm, DEFAULT_DRIVER_MEMORY_PAGES, DEFAULT_DRIVER_CAPACITY) {
        Ok(created) => created,
        Err(error) => {
            crate::serial_log!("driver: {} validation error {:?}", path, error);
            return Err("driver: WASM validation or instantiation failed");
        }
    };
    // Exactly the capabilities the index declared, nothing ambient.
    let ports = match grants.ports {
        Some((base, count)) => register_io_port(
            created.handle,
            base,
            count,
            Rights::from_bits(kit::RIGHT_DEVICE_READ | kit::RIGHT_DEVICE_WRITE),
        )
        .map_err(|_| "driver: port grant failed")?
        .raw(),
        None => 0,
    };
    let clock = if grants.clock {
        issue_embedded_capability(
            created.handle,
            clock_authority(),
            Rights::from_bits(kit::RIGHT_CLOCK_SET),
        )
        .map_err(|_| "driver: clock grant failed")?
        .raw()
    } else {
        0
    };
    let mut block = [0u8; 32];
    block[0..4].copy_from_slice(b"EDRV");
    block[4..8].copy_from_slice(&1u32.to_le_bytes());
    block[8..16].copy_from_slice(&created.console.raw().to_le_bytes());
    block[16..24].copy_from_slice(&ports.to_le_bytes());
    block[24..32].copy_from_slice(&clock.to_le_bytes());
    write_local_memory(created.handle, DRIVER_GRANTS_ADDRESS, &block)
        .map_err(|_| "driver: grant block")?;
    let result = run(created.handle, DEFAULT_DRIVER_FUEL)
        .map_err(|_| "driver: protected invocation trapped")?;
    crate::serial_log!(
        "driver: filesystem module loaded path={} id={} principal={:#x} result={}",
        path,
        created.id,
        created.principal.get(),
        result
    );
    Ok(result)
}

/// Read the signed package's driver index from protected ObjectFS. Empty
/// lines and comments are ignored; malformed entries are skipped so one bad
/// optional declaration cannot block boot.
pub unsafe fn load_system_driver_index(index_path: &str) {
    let bytes = match crate::storage::runtime::read(index_path) {
        Ok(bytes) => bytes,
        Err(error) => {
            crate::serial_log!(
                "driver: index unavailable path={} error={}",
                index_path,
                error
            );
            return;
        }
    };
    let text = match core::str::from_utf8(&bytes) {
        Ok(text) => text,
        Err(_) => {
            crate::serial_log!("driver: index rejected path={} reason=utf8", index_path);
            return;
        }
    };
    for line in text.lines() {
        let path = line.trim();
        if path.is_empty() || path.starts_with('#') || !path.starts_with("/system/drivers/") {
            continue;
        }
        match load_system_driver(path) {
            Ok(result) => crate::serial_log!("driver: indexed path={} result={}", path, result),
            Err(error) => crate::serial_log!("driver: indexed path={} error={}", path, error),
        }
    }
}

pub fn write_local_memory(
    handle: TypedHandle<DriverObject>,
    address: usize,
    bytes: &[u8],
) -> Result<(), DriverError> {
    let mut drivers = DRIVERS.lock();
    let driver = drivers
        .as_mut()
        .and_then(|arena| arena.get_mut(handle))
        .ok_or(DriverError::InvalidDriver)?;
    let end = address
        .checked_add(bytes.len())
        .ok_or(DriverError::MemoryOutOfBounds)?;
    let destination = driver
        .instance
        .as_mut()
        .ok_or(DriverError::DriverBusy)?
        .memory_mut()
        .get_mut(address..end)
        .ok_or(DriverError::MemoryOutOfBounds)?;
    destination.copy_from_slice(bytes);
    Ok(())
}

pub fn read_local_memory(
    handle: TypedHandle<DriverObject>,
    address: usize,
    output: &mut [u8],
) -> Result<(), DriverError> {
    let drivers = DRIVERS.lock();
    let driver = drivers
        .as_ref()
        .and_then(|arena| arena.get(handle))
        .ok_or(DriverError::InvalidDriver)?;
    let end = address
        .checked_add(output.len())
        .ok_or(DriverError::MemoryOutOfBounds)?;
    let source = driver
        .instance
        .as_ref()
        .ok_or(DriverError::DriverBusy)?
        .memory()
        .get(address..end)
        .ok_or(DriverError::MemoryOutOfBounds)?;
    output.copy_from_slice(source);
    Ok(())
}

pub fn run(handle: TypedHandle<DriverObject>, fuel: u64) -> Result<i32, DriverError> {
    // Move the private instance out while it executes. The registry lock is
    // held only for state transitions, so unrelated drivers can run on other
    // CPUs while a second invocation of this driver receives DriverBusy.
    let (mut instance, module, capabilities, principal, id) = {
        let mut drivers = DRIVERS.lock();
        let driver = drivers
            .as_mut()
            .and_then(|arena| arena.get_mut(handle))
            .ok_or(DriverError::InvalidDriver)?;
        let instance = driver.instance.take().ok_or(DriverError::DriverBusy)?;
        driver.state = DriverState::Running;
        (
            instance,
            Arc::clone(&driver.module),
            Arc::clone(&driver.capabilities),
            driver.principal,
            driver.id,
        )
    };

    let result = instance.invoke(&module, fuel, |memory, pointer| {
        kit::submit(memory, pointer, &capabilities, principal, id)
    });

    let mut drivers = DRIVERS.lock();
    let driver = drivers
        .as_mut()
        .and_then(|arena| arena.get_mut(handle))
        .ok_or(DriverError::InvalidDriver)?;
    driver.instance = Some(instance);
    match result {
        Ok(value) => {
            driver.state = DriverState::Ready;
            Ok(value)
        }
        Err(error) => {
            driver.state = DriverState::Trapped(error);
            Err(DriverError::Wasm(error))
        }
    }
}

pub fn state(handle: TypedHandle<DriverObject>) -> Option<DriverState> {
    DRIVERS
        .lock()
        .as_ref()?
        .get(handle)
        .map(|driver| driver.state)
}

pub fn close_capability(
    handle: TypedHandle<DriverObject>,
    token: CapabilityToken,
) -> Result<(), DriverError> {
    let drivers = DRIVERS.lock();
    let driver = drivers
        .as_ref()
        .and_then(|arena| arena.get(handle))
        .ok_or(DriverError::InvalidDriver)?;
    driver
        .capabilities
        .close(token)
        .map_err(|_| DriverError::CapabilityFailure)
}

fn driver_authority(
    handle: TypedHandle<DriverObject>,
) -> Result<
    (
        Arc<crate::objects::CapabilitySpace<'static>>,
        PrincipalId,
        u64,
    ),
    DriverError,
> {
    let drivers = DRIVERS.lock();
    let driver = drivers
        .as_ref()
        .and_then(|arena| arena.get(handle))
        .ok_or(DriverError::InvalidDriver)?;
    Ok((
        Arc::clone(&driver.capabilities),
        driver.principal,
        driver.id,
    ))
}

/// Creates a translated DMA domain. This fails closed until a platform IOMMU
/// backend has been installed.
pub unsafe fn register_dma_domain(
    driver: TypedHandle<DriverObject>,
    max_buffer_bytes: u64,
    quota_bytes: u64,
    address_bits: u8,
) -> Result<dma::DmaDomainGrant, DriverError> {
    let (capabilities, principal, id) = driver_authority(driver)?;
    dma::register_domain(
        &capabilities,
        principal,
        id,
        max_buffer_bytes,
        quota_bytes,
        address_bits,
        DmaIsolation::IommuTranslated,
        Rights::from_bits(kit::RIGHT_DMA_ALLOC | kit::RIGHT_DMA_RELEASE),
    )
}

/// Early bring-up escape hatch for explicitly trusted bus-mastering hardware.
/// Without an IOMMU, incorrect device programming can DMA outside its buffers.
pub unsafe fn register_trusted_dma_domain(
    driver: TypedHandle<DriverObject>,
    max_buffer_bytes: u64,
    quota_bytes: u64,
    address_bits: u8,
) -> Result<dma::DmaDomainGrant, DriverError> {
    let (capabilities, principal, id) = driver_authority(driver)?;
    dma::register_domain(
        &capabilities,
        principal,
        id,
        max_buffer_bytes,
        quota_bytes,
        address_bits,
        DmaIsolation::TrustedPhysical,
        Rights::from_bits(kit::RIGHT_DMA_ALLOC | kit::RIGHT_DMA_RELEASE),
    )
}

pub unsafe fn register_interrupt(
    driver: TypedHandle<DriverObject>,
    vector: u8,
) -> Result<irq::InterruptGrant, DriverError> {
    let (capabilities, principal, id) = driver_authority(driver)?;
    irq::register(
        &capabilities,
        principal,
        id,
        vector,
        Rights::from_bits(kit::RIGHT_IRQ_POLL | kit::RIGHT_IRQ_CONTROL | kit::RIGHT_IRQ_RELEASE),
    )
}

unsafe fn issue_embedded_capability(
    driver_handle: TypedHandle<DriverObject>,
    authority: &'static AuthorityRecord,
    rights: Rights,
) -> Result<CapabilityToken, DriverError> {
    let (capabilities, principal, id) = driver_authority(driver_handle)?;
    capabilities
        .issue_bootstrap(principal, rights, id, authority)
        .map_err(|_| DriverError::CapabilityFailure)
}

#[derive(Debug, Clone, Copy)]
pub struct IoPortGrant {
    pub handle: TypedHandle<IoPortDevice>,
    pub capability: CapabilityToken,
}

#[derive(Debug, Clone, Copy)]
pub struct MmioGrant {
    pub handle: TypedHandle<MmioDevice>,
    pub capability: CapabilityToken,
}

unsafe fn register_io_port_inner(
    driver: TypedHandle<DriverObject>,
    base: u16,
    count: u16,
    rights: Rights,
) -> Result<IoPortGrant, DriverError> {
    if count == 0 {
        return Err(DriverError::InvalidConfiguration);
    }
    init();
    let (_, _, driver_id) = driver_authority(driver)?;
    let handle = IO_PORTS
        .lock()
        .as_mut()
        .unwrap()
        .allocate(IoPortDevice::new(base, count))
        .ok_or(DriverError::ArenaExhausted)?;
    let authority_ptr = {
        let mut ports = IO_PORTS.lock();
        let object = ports.as_mut().unwrap().get_mut(handle).unwrap();
        let policy = PolicyId::new(0x4452_5644_4556_4943).unwrap();
        object
            .bind(
                driver_id,
                AuthorityRecord::new(handle.as_raw(), policy, 1).unwrap(),
            )
            .unwrap() as *const AuthorityRecord
    };
    let capability = match issue_embedded_capability(driver, &*authority_ptr, rights) {
        Ok(capability) => capability,
        Err(error) => {
            IO_PORTS.lock().as_mut().unwrap().free(handle).ok();
            return Err(error);
        }
    };
    Ok(IoPortGrant { handle, capability })
}

pub unsafe fn register_io_port(
    driver: TypedHandle<DriverObject>,
    base: u16,
    count: u16,
    rights: Rights,
) -> Result<CapabilityToken, DriverError> {
    register_io_port_inner(driver, base, count, rights).map(|grant| grant.capability)
}

pub unsafe fn register_io_port_managed(
    driver: TypedHandle<DriverObject>,
    base: u16,
    count: u16,
    rights: Rights,
) -> Result<IoPortGrant, DriverError> {
    register_io_port_inner(driver, base, count, rights)
}

unsafe fn register_mmio_inner(
    driver: TypedHandle<DriverObject>,
    base: *mut u8,
    size: usize,
    irq: Option<u8>,
    rights: Rights,
) -> Result<MmioGrant, DriverError> {
    if base.is_null() || size == 0 {
        return Err(DriverError::InvalidConfiguration);
    }
    init();
    let (_, _, driver_id) = driver_authority(driver)?;
    let handle = MMIO_DEVICES
        .lock()
        .as_mut()
        .unwrap()
        .allocate(MmioDevice::new(base, size, irq))
        .ok_or(DriverError::ArenaExhausted)?;
    let authority_ptr = {
        let mut devices = MMIO_DEVICES.lock();
        let object = devices.as_mut().unwrap().get_mut(handle).unwrap();
        let policy = PolicyId::new(0x4452_5644_4556_4943).unwrap();
        object
            .bind(
                driver_id,
                AuthorityRecord::new(handle.as_raw(), policy, 1).unwrap(),
            )
            .unwrap() as *const AuthorityRecord
    };
    let capability = match issue_embedded_capability(driver, &*authority_ptr, rights) {
        Ok(capability) => capability,
        Err(error) => {
            MMIO_DEVICES.lock().as_mut().unwrap().free(handle).ok();
            return Err(error);
        }
    };
    Ok(MmioGrant { handle, capability })
}

pub unsafe fn register_mmio(
    driver: TypedHandle<DriverObject>,
    base: *mut u8,
    size: usize,
    irq: Option<u8>,
    rights: Rights,
) -> Result<CapabilityToken, DriverError> {
    register_mmio_inner(driver, base, size, irq, rights).map(|grant| grant.capability)
}

pub unsafe fn register_mmio_managed(
    driver: TypedHandle<DriverObject>,
    base: *mut u8,
    size: usize,
    irq: Option<u8>,
    rights: Rights,
) -> Result<MmioGrant, DriverError> {
    register_mmio_inner(driver, base, size, irq, rights)
}

pub fn quiesce_mmio(handle: TypedHandle<MmioDevice>) -> bool {
    MMIO_DEVICES
        .lock()
        .as_mut()
        .and_then(|arena| arena.get_mut(handle))
        .is_some_and(MmioDevice::quiesce)
}

pub fn resume_mmio(handle: TypedHandle<MmioDevice>) -> bool {
    MMIO_DEVICES
        .lock()
        .as_mut()
        .and_then(|arena| arena.get_mut(handle))
        .is_some_and(MmioDevice::resume)
}

pub fn fault_mmio(handle: TypedHandle<MmioDevice>) -> bool {
    MMIO_DEVICES
        .lock()
        .as_mut()
        .and_then(|arena| arena.get_mut(handle))
        .is_some_and(|device| {
            device.fault();
            true
        })
}

pub fn mmio_state(handle: TypedHandle<MmioDevice>) -> Option<DeviceState> {
    MMIO_DEVICES
        .lock()
        .as_ref()?
        .get(handle)
        .map(MmioDevice::state)
}

pub fn hot_remove_mmio(
    driver: TypedHandle<DriverObject>,
    grant: MmioGrant,
) -> Result<(), DriverError> {
    let (capabilities, _, driver_id) = driver_authority(driver)?;
    {
        let mut devices = MMIO_DEVICES.lock();
        let device = devices
            .as_mut()
            .and_then(|arena| arena.get_mut(grant.handle))
            .ok_or(DriverError::InvalidDevice)?;
        if device.owner_driver() != driver_id {
            return Err(DriverError::CapabilityFailure);
        }
        device.remove();
    }
    capabilities
        .close(grant.capability)
        .map_err(|_| DriverError::CapabilityFailure)
}

pub(crate) fn read_port_u8(object: EmuruHandle, offset: u64) -> Option<u8> {
    let offset = u16::try_from(offset).ok()?;
    IO_PORTS
        .lock()
        .as_ref()?
        .get(TypedHandle::from_raw_handle(object))?
        .read_u8_checked(offset)
}
pub(crate) fn write_port_u8(object: EmuruHandle, offset: u64, value: u8) -> bool {
    let Ok(offset) = u16::try_from(offset) else {
        return false;
    };
    IO_PORTS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(|device| device.write_u8_checked(offset, value))
}
pub(crate) fn read_mmio_u32(object: EmuruHandle, offset: u64) -> Option<u32> {
    let offset = usize::try_from(offset).ok()?;
    MMIO_DEVICES
        .lock()
        .as_ref()?
        .get(TypedHandle::from_raw_handle(object))?
        .read_u32_checked(offset)
}
pub(crate) fn write_mmio_u32(object: EmuruHandle, offset: u64, value: u32) -> bool {
    let Ok(offset) = usize::try_from(offset) else {
        return false;
    };
    MMIO_DEVICES
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(|device| device.write_u32_checked(offset, value))
}

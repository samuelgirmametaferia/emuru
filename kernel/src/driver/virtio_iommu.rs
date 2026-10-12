//! VirtIO-IOMMU PCI backend.
//!
//! The bootstrap implementation deliberately keeps one synchronous request at
//! a time. It creates real endpoint domains and exact IOVA mappings; devices
//! outside an attached domain remain in the platform's boot-bypass policy.

use super::iommu::{IommuBackend, IommuError};
use super::pci::{self, MemoryBar, PciFunction};
use crate::memory::{self, PhysAddr};
use crate::sync::Spinlock;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, AtomicU64, Ordering};

const VIRTIO_VENDOR_ID: u16 = 0x1af4;
const VIRTIO_IOMMU_DEVICE_ID: u16 = 0x1057;
const PCI_CAP_VENDOR_SPECIFIC: u8 = 0x09;
const VIRTIO_PCI_CAP_COMMON_CFG: u8 = 1;
const VIRTIO_PCI_CAP_NOTIFY_CFG: u8 = 2;
const VIRTIO_PCI_CAP_DEVICE_CFG: u8 = 4;

const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;

const FEATURE_INPUT_RANGE: u64 = 1 << 0;
const FEATURE_DOMAIN_RANGE: u64 = 1 << 1;
const FEATURE_MAP_UNMAP: u64 = 1 << 2;
const FEATURE_MMIO: u64 = 1 << 5;
const FEATURE_BYPASS_CONFIG: u64 = 1 << 6;
const FEATURE_VERSION_1: u64 = 1 << 32;

const REQUEST_QUEUE: u16 = 0;
const QUEUE_DEPTH: u16 = 16;
const RESPONSE_OFFSET: usize = 256;
const CONTROL_BYTES: usize = 4096;
const VIRTQ_DESC_F_NEXT: u16 = 1;
const VIRTQ_DESC_F_WRITE: u16 = 2;
const POLL_LIMIT: usize = 20_000_000;

const REQUEST_ATTACH: u8 = 1;
const REQUEST_DETACH: u8 = 2;
const REQUEST_MAP: u8 = 3;
const REQUEST_UNMAP: u8 = 4;
const STATUS_OK: u8 = 0;
const MAP_READ: u32 = 1;
const MAP_WRITE: u32 = 2;
const MAP_MMIO: u32 = 4;

#[derive(Clone, Copy)]
struct CapabilityRegion {
    pointer: *mut u8,
    length: usize,
}

unsafe impl Send for CapabilityRegion {}

struct DmaMemory {
    pointer: *mut u8,
    physical: PhysAddr,
    order: usize,
    bytes: usize,
}

unsafe impl Send for DmaMemory {}

impl DmaMemory {
    unsafe fn new(bytes: usize) -> Result<Self, IommuError> {
        let pages = bytes.checked_add(4095).ok_or(IommuError::MapFailed)? / 4096;
        let frames = pages
            .checked_next_power_of_two()
            .ok_or(IommuError::MapFailed)?;
        let order = frames.trailing_zeros() as usize;
        let physical = memory::pmm::allocate_frame(order).ok_or(IommuError::MapFailed)?;
        let allocated = frames * 4096;
        let pointer = (memory::vmm::get_hhdm_offset() + physical.as_u64()) as *mut u8;
        core::ptr::write_bytes(pointer, 0, allocated);
        Ok(Self {
            pointer,
            physical,
            order,
            bytes: allocated,
        })
    }

    fn physical(&self) -> u64 {
        self.physical.as_u64()
    }
}

impl Drop for DmaMemory {
    fn drop(&mut self) {
        unsafe {
            core::ptr::write_bytes(self.pointer, 0, self.bytes);
            memory::pmm::free_frame(self.physical, self.order);
        }
    }
}

struct RequestQueue {
    ring: DmaMemory,
    control: DmaMemory,
    depth: u16,
    available_offset: usize,
    used_offset: usize,
    available_index: u16,
    used_index: u16,
    notify: *mut u16,
}

unsafe impl Send for RequestQueue {}

impl RequestQueue {
    unsafe fn new(
        common: CapabilityRegion,
        notify_region: CapabilityRegion,
        notify_multiplier: u32,
    ) -> Result<Self, IommuError> {
        write_u16(common, 22, REQUEST_QUEUE)?;
        let offered = read_u16(common, 24)?;
        let depth = core::cmp::min(offered, QUEUE_DEPTH);
        if depth < 2 {
            return Err(IommuError::MapFailed);
        }
        write_u16(common, 24, depth)?;
        write_u16(common, 26, u16::MAX)?;
        let available_offset = depth as usize * 16;
        let used_offset =
            align_up(available_offset + 6 + depth as usize * 2, 4).ok_or(IommuError::MapFailed)?;
        let ring_bytes = used_offset
            .checked_add(6 + depth as usize * 8)
            .ok_or(IommuError::MapFailed)?;
        let ring = DmaMemory::new(ring_bytes)?;
        let control = DmaMemory::new(CONTROL_BYTES)?;
        write_u64(common, 32, ring.physical())?;
        write_u64(common, 40, ring.physical() + available_offset as u64)?;
        write_u64(common, 48, ring.physical() + used_offset as u64)?;
        let notify_offset = read_u16(common, 30)? as usize;
        let byte_offset = notify_offset
            .checked_mul(notify_multiplier as usize)
            .ok_or(IommuError::MapFailed)?;
        if byte_offset
            .checked_add(2)
            .is_none_or(|end| end > notify_region.length)
        {
            return Err(IommuError::MapFailed);
        }
        let notify = notify_region.pointer.add(byte_offset) as *mut u16;
        write_u16(common, 28, 1)?;
        Ok(Self {
            ring,
            control,
            depth,
            available_offset,
            used_offset,
            available_index: 0,
            used_index: 0,
            notify,
        })
    }

    unsafe fn begin(&mut self, request_type: u8) {
        core::ptr::write_bytes(self.control.pointer, 0, self.control.bytes);
        write_volatile(self.control.pointer, request_type);
        write_volatile(self.control.pointer.add(RESPONSE_OFFSET), 0xff);
    }

    unsafe fn submit(&mut self, request_bytes: usize) -> Result<(), IommuError> {
        if request_bytes < 4 || request_bytes > RESPONSE_OFFSET {
            return Err(IommuError::MapFailed);
        }
        self.descriptor(
            0,
            self.control.physical(),
            request_bytes as u32,
            VIRTQ_DESC_F_NEXT,
            1,
        );
        self.descriptor(
            1,
            self.control.physical() + RESPONSE_OFFSET as u64,
            4,
            VIRTQ_DESC_F_WRITE,
            0,
        );
        let slot = self.available_index % self.depth;
        write_volatile(
            self.ring
                .pointer
                .add(self.available_offset + 4 + slot as usize * 2) as *mut u16,
            0,
        );
        self.available_index = self.available_index.wrapping_add(1);
        fence(Ordering::Release);
        write_volatile(
            self.ring.pointer.add(self.available_offset + 2) as *mut u16,
            self.available_index,
        );
        write_volatile(self.notify, REQUEST_QUEUE);
        let expected = self.used_index.wrapping_add(1);
        for _ in 0..POLL_LIMIT {
            if read_volatile(self.ring.pointer.add(self.used_offset + 2) as *const u16) == expected
            {
                fence(Ordering::Acquire);
                let used_slot = self.used_index % self.depth;
                let used = self.used_offset + 4 + used_slot as usize * 8;
                let id = read_volatile(self.ring.pointer.add(used) as *const u32);
                let written = read_volatile(self.ring.pointer.add(used + 4) as *const u32);
                self.used_index = expected;
                if id != 0 || written != 4 {
                    return Err(IommuError::MapFailed);
                }
                return if read_volatile(self.control.pointer.add(RESPONSE_OFFSET)) == STATUS_OK {
                    Ok(())
                } else {
                    Err(IommuError::MapFailed)
                };
            }
            core::hint::spin_loop();
        }
        Err(IommuError::MapFailed)
    }

    unsafe fn attach(&mut self, domain: u32, endpoint: u32) -> Result<(), IommuError> {
        self.begin(REQUEST_ATTACH);
        self.write32(4, domain);
        self.write32(8, endpoint);
        self.submit(20).map_err(|_| IommuError::AttachFailed)
    }

    unsafe fn detach(&mut self, domain: u32, endpoint: u32) -> Result<(), IommuError> {
        self.begin(REQUEST_DETACH);
        self.write32(4, domain);
        self.write32(8, endpoint);
        self.submit(20).map_err(|_| IommuError::DetachFailed)
    }

    unsafe fn map(
        &mut self,
        domain: u32,
        virtual_start: u64,
        physical_start: u64,
        length: usize,
        flags: u32,
    ) -> Result<(), IommuError> {
        let virtual_end = virtual_start
            .checked_add(length as u64)
            .and_then(|end| end.checked_sub(1))
            .ok_or(IommuError::MapFailed)?;
        self.begin(REQUEST_MAP);
        self.write32(4, domain);
        self.write64(8, virtual_start);
        self.write64(16, virtual_end);
        self.write64(24, physical_start);
        self.write32(32, flags);
        self.submit(36)
    }

    unsafe fn unmap(
        &mut self,
        domain: u32,
        virtual_start: u64,
        length: usize,
    ) -> Result<(), IommuError> {
        let virtual_end = virtual_start
            .checked_add(length as u64)
            .and_then(|end| end.checked_sub(1))
            .ok_or(IommuError::UnmapFailed)?;
        self.begin(REQUEST_UNMAP);
        self.write32(4, domain);
        self.write64(8, virtual_start);
        self.write64(16, virtual_end);
        self.submit(28).map_err(|_| IommuError::UnmapFailed)
    }

    unsafe fn write32(&mut self, offset: usize, value: u32) {
        write_volatile(self.control.pointer.add(offset) as *mut u32, value);
    }

    unsafe fn write64(&mut self, offset: usize, value: u64) {
        write_volatile(self.control.pointer.add(offset) as *mut u64, value);
    }

    unsafe fn descriptor(
        &mut self,
        index: usize,
        address: u64,
        length: u32,
        flags: u16,
        next: u16,
    ) {
        let descriptor = self.ring.pointer.add(index * 16);
        write_volatile(descriptor as *mut u64, address);
        write_volatile(descriptor.add(8) as *mut u32, length);
        write_volatile(descriptor.add(12) as *mut u16, flags);
        write_volatile(descriptor.add(14) as *mut u16, next);
    }
}

struct VirtioIommuDevice {
    _function: PciFunction,
    common: CapabilityRegion,
    queue: RequestQueue,
    input_start: u64,
    input_end: u64,
    domain_start: u32,
    domain_end: u32,
    mmio: bool,
    mappings: u64,
}

unsafe impl Send for VirtioIommuDevice {}

static DEVICE: Spinlock<Option<VirtioIommuDevice>> = Spinlock::new(None);
static MAP_OPERATIONS: AtomicU64 = AtomicU64::new(0);
static UNMAP_OPERATIONS: AtomicU64 = AtomicU64::new(0);

static BACKEND: IommuBackend = unsafe {
    IommuBackend::new(
        core::ptr::null_mut(),
        backend_map,
        backend_map_mmio,
        backend_unmap,
        backend_attach,
        backend_detach,
    )
};

pub unsafe fn probe() -> Result<bool, IommuError> {
    if DEVICE.lock().is_some() {
        return Ok(true);
    }
    let Some(function) = pci::find_vendor_device(VIRTIO_VENDOR_ID, VIRTIO_IOMMU_DEVICE_ID) else {
        return Ok(false);
    };
    let capabilities = function.capabilities().map_err(|_| IommuError::MapFailed)?;
    let mut bars: [Option<MemoryBar>; 6] = [None; 6];
    let mut common = None;
    let mut notify = None;
    let mut device_config = None;
    let mut notify_multiplier = 0;
    for capability in capabilities {
        if capability.id != PCI_CAP_VENDOR_SPECIFIC {
            continue;
        }
        let length = function.read_u8(capability.offset.wrapping_add(2));
        let kind = function.read_u8(capability.offset.wrapping_add(3));
        if !matches!(
            kind,
            VIRTIO_PCI_CAP_COMMON_CFG | VIRTIO_PCI_CAP_NOTIFY_CFG | VIRTIO_PCI_CAP_DEVICE_CFG
        ) {
            continue;
        }
        let bar_index = function.read_u8(capability.offset.wrapping_add(4));
        if length < 16 || bar_index >= 6 {
            return Err(IommuError::MapFailed);
        }
        let offset = function.read_u32(capability.offset.wrapping_add(8)) as u64;
        let bytes = function.read_u32(capability.offset.wrapping_add(12)) as u64;
        let bar = match bars[bar_index as usize] {
            Some(bar) => bar,
            None => {
                let bar = function
                    .memory_bar(bar_index)
                    .ok_or(IommuError::MapFailed)?;
                bars[bar_index as usize] = Some(bar);
                bar
            }
        };
        if bytes == 0 || offset.checked_add(bytes).is_none_or(|end| end > bar.size) {
            return Err(IommuError::MapFailed);
        }
        let pointer = memory::vmm::map_mmio(bar.physical_address + offset, bytes as usize)
            .map_err(|_| IommuError::MapFailed)?;
        let region = CapabilityRegion {
            pointer,
            length: bytes as usize,
        };
        match kind {
            VIRTIO_PCI_CAP_COMMON_CFG => common = Some(region),
            VIRTIO_PCI_CAP_NOTIFY_CFG => {
                if length < 20 {
                    return Err(IommuError::MapFailed);
                }
                notify_multiplier = function.read_u32(capability.offset.wrapping_add(16));
                notify = Some(region);
            }
            VIRTIO_PCI_CAP_DEVICE_CFG => device_config = Some(region),
            _ => {}
        }
    }
    let common = common.ok_or(IommuError::MapFailed)?;
    let notify = notify.ok_or(IommuError::MapFailed)?;
    let config = device_config.ok_or(IommuError::MapFailed)?;
    if notify_multiplier == 0 {
        return Err(IommuError::MapFailed);
    }
    function.enable_memory_space();
    write_u8(common, 20, 0)?;
    let mut reset = false;
    for _ in 0..POLL_LIMIT {
        if read_u8(common, 20)? == 0 {
            reset = true;
            break;
        }
        core::hint::spin_loop();
    }
    if !reset {
        return Err(IommuError::MapFailed);
    }
    write_u8(common, 20, STATUS_ACKNOWLEDGE | STATUS_DRIVER)?;
    write_u32(common, 0, 0)?;
    let low = read_u32(common, 4)? as u64;
    write_u32(common, 0, 1)?;
    let high = read_u32(common, 4)? as u64;
    let offered = low | high << 32;
    if offered & (FEATURE_VERSION_1 | FEATURE_MAP_UNMAP)
        != (FEATURE_VERSION_1 | FEATURE_MAP_UNMAP)
    {
        fail(common);
        return Err(IommuError::MapFailed);
    }
    let accepted_low = offered
        & (FEATURE_INPUT_RANGE
            | FEATURE_DOMAIN_RANGE
            | FEATURE_MAP_UNMAP
            | FEATURE_MMIO
            | FEATURE_BYPASS_CONFIG);
    write_u32(common, 8, 0)?;
    write_u32(common, 12, accepted_low as u32)?;
    write_u32(common, 8, 1)?;
    write_u32(common, 12, 1)?;
    write_u8(
        common,
        20,
        STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK,
    )?;
    if read_u8(common, 20)? & STATUS_FEATURES_OK == 0 {
        fail(common);
        return Err(IommuError::MapFailed);
    }
    let page_mask = read_u64(config, 0)?;
    if page_mask & (1 << 12) == 0 {
        fail(common);
        return Err(IommuError::MapFailed);
    }
    let (input_start, input_end) = if accepted_low & FEATURE_INPUT_RANGE != 0 {
        (read_u64(config, 8)?, read_u64(config, 16)?)
    } else {
        (0, u64::MAX)
    };
    let (domain_start, domain_end) = if accepted_low & FEATURE_DOMAIN_RANGE != 0 {
        (read_u32(config, 24)?, read_u32(config, 28)?)
    } else {
        (0, u32::MAX)
    };
    let queue = RequestQueue::new(common, notify, notify_multiplier)?;
    function.enable_memory_and_bus_mastering();
    write_u8(
        common,
        20,
        STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
    )?;
    *DEVICE.lock() = Some(VirtioIommuDevice {
        _function: function,
        common,
        queue,
        input_start,
        input_end,
        domain_start,
        domain_end,
        mmio: accepted_low & FEATURE_MMIO != 0,
        mappings: 0,
    });
    super::iommu::install(&BACKEND)?;
    crate::serial_log!(
        "virtio-iommu: translated DMA ready iova={:#x}..={:#x} domains={}..={} mmio={}",
        input_start,
        input_end,
        domain_start,
        domain_end,
        accepted_low & FEATURE_MMIO != 0
    );
    Ok(true)
}

unsafe fn backend_attach(_: *mut (), domain: u64, endpoint: u32) -> Result<(), IommuError> {
    let domain = u32::try_from(domain).map_err(|_| IommuError::AttachFailed)?;
    let mut devices = DEVICE.lock();
    let device = devices.as_mut().ok_or(IommuError::Unavailable)?;
    if domain < device.domain_start || domain > device.domain_end {
        return Err(IommuError::AttachFailed);
    }
    device.queue.attach(domain, endpoint)
}

unsafe fn backend_detach(_: *mut (), domain: u64, endpoint: u32) -> Result<(), IommuError> {
    let domain = u32::try_from(domain).map_err(|_| IommuError::DetachFailed)?;
    DEVICE
        .lock()
        .as_mut()
        .ok_or(IommuError::Unavailable)?
        .queue
        .detach(domain, endpoint)
}

unsafe fn backend_map(
    _: *mut (),
    domain: u64,
    physical: PhysAddr,
    length: usize,
) -> Result<u64, IommuError> {
    map_inner(domain, physical.as_u64(), length, MAP_READ | MAP_WRITE)
}

unsafe fn backend_map_mmio(
    _: *mut (),
    domain: u64,
    physical: u64,
    length: usize,
) -> Result<u64, IommuError> {
    let devices = DEVICE.lock();
    if !devices.as_ref().is_some_and(|device| device.mmio) {
        return Err(IommuError::MapFailed);
    }
    drop(devices);
    map_inner(domain, physical, length, MAP_READ | MAP_WRITE | MAP_MMIO)
}

unsafe fn map_inner(
    domain: u64,
    physical: u64,
    length: usize,
    flags: u32,
) -> Result<u64, IommuError> {
    if length < 4096 || length & 4095 != 0 || physical & 4095 != 0 {
        return Err(IommuError::MapFailed);
    }
    let domain = u32::try_from(domain).map_err(|_| IommuError::MapFailed)?;
    let mut devices = DEVICE.lock();
    let device = devices.as_mut().ok_or(IommuError::Unavailable)?;
    let end = physical
        .checked_add(length as u64)
        .and_then(|end| end.checked_sub(1))
        .ok_or(IommuError::MapFailed)?;
    if domain < device.domain_start
        || domain > device.domain_end
        || physical < device.input_start
        || end > device.input_end
    {
        return Err(IommuError::MapFailed);
    }
    device
        .queue
        .map(domain, physical, physical, length, flags)?;
    device.mappings = device.mappings.saturating_add(1);
    MAP_OPERATIONS.fetch_add(1, Ordering::Relaxed);
    Ok(physical)
}

unsafe fn backend_unmap(
    _: *mut (),
    domain: u64,
    device_address: u64,
    length: usize,
) -> Result<(), IommuError> {
    let domain = u32::try_from(domain).map_err(|_| IommuError::UnmapFailed)?;
    let mut devices = DEVICE.lock();
    let device = devices.as_mut().ok_or(IommuError::Unavailable)?;
    device.queue.unmap(domain, device_address, length)?;
    device.mappings = device.mappings.saturating_sub(1);
    UNMAP_OPERATIONS.fetch_add(1, Ordering::Relaxed);
    Ok(())
}

pub fn operation_counts() -> (u64, u64) {
    (
        MAP_OPERATIONS.load(Ordering::Acquire),
        UNMAP_OPERATIONS.load(Ordering::Acquire),
    )
}

impl Drop for VirtioIommuDevice {
    fn drop(&mut self) {
        unsafe {
            let _ = write_u8(self.common, 20, 0);
        }
    }
}

unsafe fn fail(common: CapabilityRegion) {
    if let Ok(status) = read_u8(common, 20) {
        let _ = write_u8(common, 20, status | STATUS_FAILED);
    }
    let _ = write_u8(common, 20, 0);
}

fn align_up(value: usize, alignment: usize) -> Option<usize> {
    value
        .checked_add(alignment - 1)
        .map(|value| value & !(alignment - 1))
}

unsafe fn read_u8(region: CapabilityRegion, offset: usize) -> Result<u8, IommuError> {
    if offset >= region.length {
        return Err(IommuError::MapFailed);
    }
    Ok(read_volatile(region.pointer.add(offset)))
}

unsafe fn read_u16(region: CapabilityRegion, offset: usize) -> Result<u16, IommuError> {
    if offset.checked_add(2).is_none_or(|end| end > region.length) || offset & 1 != 0 {
        return Err(IommuError::MapFailed);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u16))
}

unsafe fn read_u32(region: CapabilityRegion, offset: usize) -> Result<u32, IommuError> {
    if offset.checked_add(4).is_none_or(|end| end > region.length) || offset & 3 != 0 {
        return Err(IommuError::MapFailed);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u32))
}

unsafe fn read_u64(region: CapabilityRegion, offset: usize) -> Result<u64, IommuError> {
    if offset.checked_add(8).is_none_or(|end| end > region.length) || offset & 7 != 0 {
        return Err(IommuError::MapFailed);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u64))
}

unsafe fn write_u8(region: CapabilityRegion, offset: usize, value: u8) -> Result<(), IommuError> {
    if offset >= region.length {
        return Err(IommuError::MapFailed);
    }
    write_volatile(region.pointer.add(offset), value);
    Ok(())
}

unsafe fn write_u16(region: CapabilityRegion, offset: usize, value: u16) -> Result<(), IommuError> {
    if offset.checked_add(2).is_none_or(|end| end > region.length) || offset & 1 != 0 {
        return Err(IommuError::MapFailed);
    }
    write_volatile(region.pointer.add(offset) as *mut u16, value);
    Ok(())
}

unsafe fn write_u32(region: CapabilityRegion, offset: usize, value: u32) -> Result<(), IommuError> {
    if offset.checked_add(4).is_none_or(|end| end > region.length) || offset & 3 != 0 {
        return Err(IommuError::MapFailed);
    }
    write_volatile(region.pointer.add(offset) as *mut u32, value);
    Ok(())
}

unsafe fn write_u64(region: CapabilityRegion, offset: usize, value: u64) -> Result<(), IommuError> {
    if offset.checked_add(8).is_none_or(|end| end > region.length) || offset & 7 != 0 {
        return Err(IommuError::MapFailed);
    }
    write_volatile(region.pointer.add(offset) as *mut u64, value);
    Ok(())
}

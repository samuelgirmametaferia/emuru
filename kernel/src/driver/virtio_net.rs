//! Modern VirtIO-net PCI transport.
//!
//! The transport deliberately starts with split virtqueues and polling. Packet
//! protocol work never runs in interrupt context; callers poll RX from ordinary
//! kernel/user execution, making the latency/synchronization boundary explicit.

use super::pci::{self, MemoryBar, PciFunction};
use crate::memory::{self, PhysAddr};
use crate::sync::Spinlock;
use alloc::vec::Vec;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, AtomicPtr, AtomicU16, Ordering};

const VIRTIO_VENDOR_ID: u16 = 0x1af4;
const VIRTIO_NET_DEVICE_ID: u16 = 0x1041;
const PCI_CAP_VENDOR_SPECIFIC: u8 = 0x09;
const CAP_COMMON: u8 = 1;
const CAP_NOTIFY: u8 = 2;
const CAP_DEVICE: u8 = 4;

const STATUS_ACK: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;
const F_MAC: u64 = 1 << 5;
const F_VERSION_1: u64 = 1 << 32;
const F_ACCESS_PLATFORM: u64 = 1 << 33;

const RX_QUEUE: u16 = 0;
const TX_QUEUE: u16 = 1;
const QUEUE_DEPTH: u16 = 64;
const PACKET_BYTES: usize = 2048;
/// struct virtio_net_hdr with num_buffers: always 12 bytes once VERSION_1 is negotiated.
const NET_HEADER_BYTES: usize = 12;
const NET_DMA_DOMAIN_ID: u64 = 2;
const POLL_LIMIT: usize = 20_000_000;
const DESC_F_NEXT: u16 = 1;
const DESC_F_WRITE: u16 = 2;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VirtioNetError {
    MissingCapability,
    InvalidCapability,
    InvalidBar,
    MapFailed,
    Unsupported,
    QueueUnavailable,
    FeatureNegotiation,
    AllocationFailed,
    IommuFailure,
    Timeout,
    FrameTooLarge,
    DeviceUnavailable,
}

#[derive(Clone, Copy)]
struct Region {
    pointer: *mut u8,
    length: usize,
}
unsafe impl Send for Region {}

pub(super) struct DmaRegion {
    pub(super) pointer: *mut u8,
    physical: PhysAddr,
    order: usize,
    bytes: usize,
    pub(super) device_address: u64,
    dma_domain: Option<u64>,
}
unsafe impl Send for DmaRegion {}

impl DmaRegion {
    pub(super) unsafe fn new(
        bytes: usize,
        dma_domain: Option<u64>,
    ) -> Result<Self, VirtioNetError> {
        if bytes == 0 {
            return Err(VirtioNetError::AllocationFailed);
        }
        let pages = bytes
            .checked_add(4095)
            .ok_or(VirtioNetError::AllocationFailed)?
            / 4096;
        let frames = pages
            .checked_next_power_of_two()
            .ok_or(VirtioNetError::AllocationFailed)?;
        let order = frames.trailing_zeros() as usize;
        let physical =
            memory::pmm::allocate_frame(order).ok_or(VirtioNetError::AllocationFailed)?;
        let allocated = frames * 4096;
        let pointer = (memory::vmm::get_hhdm_offset() + physical.as_u64()) as *mut u8;
        core::ptr::write_bytes(pointer, 0, allocated);
        let device_address = match dma_domain {
            Some(domain) => match super::iommu::map(domain, physical, allocated) {
                Ok(address) => address,
                Err(_) => {
                    memory::pmm::free_frame(physical, order);
                    return Err(VirtioNetError::IommuFailure);
                }
            },
            None => physical.as_u64(),
        };
        Ok(Self {
            pointer,
            physical,
            order,
            bytes: allocated,
            device_address,
            dma_domain,
        })
    }
}

impl Drop for DmaRegion {
    fn drop(&mut self) {
        unsafe {
            if let Some(domain) = self.dma_domain {
                if super::iommu::unmap(domain, self.device_address, self.bytes).is_err() {
                    crate::serial_log!(
                        "virtio-net: IOMMU unmap failed; leaking DMA region fail-safe"
                    );
                    return;
                }
            }
            core::ptr::write_bytes(self.pointer, 0, self.bytes);
            memory::pmm::free_frame(self.physical, self.order);
        }
    }
}

pub(super) struct NetDmaDomain {
    pub(super) id: u64,
    endpoint: u32,
}
impl NetDmaDomain {
    pub(super) fn attach(function: PciFunction) -> Result<Option<Self>, VirtioNetError> {
        if !super::iommu::available() {
            return Ok(None);
        }
        let endpoint = function.requester_id();
        super::iommu::attach_endpoint(NET_DMA_DOMAIN_ID, endpoint)
            .map_err(|_| VirtioNetError::IommuFailure)?;
        Ok(Some(Self {
            id: NET_DMA_DOMAIN_ID,
            endpoint,
        }))
    }
}
impl Drop for NetDmaDomain {
    fn drop(&mut self) {
        let _ = super::iommu::detach_endpoint(self.id, self.endpoint);
    }
}

struct SplitQueue {
    ring: DmaRegion,
    packets: DmaRegion,
    queue_index: u16,
    depth: u16,
    available_offset: usize,
    used_offset: usize,
    available_index: u16,
    used_index: u16,
    notify: *mut u16,
}
unsafe impl Send for SplitQueue {}

impl SplitQueue {
    unsafe fn new(
        common: Region,
        notify_region: Region,
        notify_multiplier: u32,
        queue_index: u16,
        dma_domain: Option<u64>,
    ) -> Result<Self, VirtioNetError> {
        write_u16(common, 22, queue_index)?;
        let offered = read_u16(common, 24)?;
        let depth = core::cmp::min(offered, QUEUE_DEPTH);
        if depth < 2 {
            return Err(VirtioNetError::QueueUnavailable);
        }
        write_u16(common, 24, depth)?;
        write_u16(common, 26, u16::MAX)?; // polling: no MSI-X vector
        let desc_bytes = depth as usize * 16;
        let available_offset = desc_bytes;
        let available_bytes = 6 + depth as usize * 2;
        let used_offset = align_up(available_offset + available_bytes, 4)
            .ok_or(VirtioNetError::AllocationFailed)?;
        let used_bytes = 6 + depth as usize * 8;
        let ring_bytes = used_offset
            .checked_add(used_bytes)
            .ok_or(VirtioNetError::AllocationFailed)?;
        let ring = DmaRegion::new(ring_bytes, dma_domain)?;
        let packets = DmaRegion::new(depth as usize * PACKET_BYTES, dma_domain)?;
        write_u64(common, 32, ring.device_address)?;
        write_u64(common, 40, ring.device_address + available_offset as u64)?;
        write_u64(common, 48, ring.device_address + used_offset as u64)?;
        let notify_offset = read_u16(common, 30)? as usize;
        let byte_offset = notify_offset
            .checked_mul(notify_multiplier as usize)
            .ok_or(VirtioNetError::InvalidCapability)?;
        if byte_offset
            .checked_add(2)
            .is_none_or(|end| end > notify_region.length)
        {
            return Err(VirtioNetError::InvalidCapability);
        }
        let notify = notify_region.pointer.add(byte_offset) as *mut u16;
        write_u16(common, 28, 1)?;
        Ok(Self {
            ring,
            packets,
            queue_index,
            depth,
            available_offset,
            used_offset,
            available_index: 0,
            used_index: 0,
            notify,
        })
    }

    unsafe fn descriptor(&self, id: u16, address: u64, length: u32, flags: u16) {
        let desc = self.ring.pointer.add(id as usize * 16);
        write_volatile(desc as *mut u64, address);
        write_volatile(desc.add(8) as *mut u32, length);
        write_volatile(desc.add(12) as *mut u16, flags);
        write_volatile(desc.add(14) as *mut u16, 0);
    }

    unsafe fn push_available(&mut self, id: u16) {
        let slot = self.available_index % self.depth;
        write_volatile(
            self.ring
                .pointer
                .add(self.available_offset + 4 + slot as usize * 2) as *mut u16,
            id,
        );
        fence(Ordering::Release);
        self.available_index = self.available_index.wrapping_add(1);
        write_volatile(
            self.ring.pointer.add(self.available_offset + 2) as *mut u16,
            self.available_index,
        );
    }

    unsafe fn notify(&self) {
        fence(Ordering::SeqCst);
        write_volatile(self.notify, self.queue_index);
    }

    unsafe fn used_available(&self) -> u16 {
        read_volatile(self.ring.pointer.add(self.used_offset + 2) as *const u16)
    }

    unsafe fn pop_used(&mut self) -> Option<(u16, u32)> {
        let published = self.used_available();
        if self.used_index == published {
            return None;
        }
        fence(Ordering::Acquire);
        let slot = self.used_index % self.depth;
        let entry = self
            .ring
            .pointer
            .add(self.used_offset + 4 + slot as usize * 8);
        let id = read_volatile(entry as *const u32);
        let len = read_volatile(entry.add(4) as *const u32);
        self.used_index = self.used_index.wrapping_add(1);
        if id >= self.depth as u32 {
            return None;
        }
        Some((id as u16, len))
    }

    fn packet_pointer(&self, id: u16) -> *mut u8 {
        unsafe { self.packets.pointer.add(id as usize * PACKET_BYTES) }
    }
    fn packet_device_address(&self, id: u16) -> u64 {
        self.packets.device_address + id as u64 * PACKET_BYTES as u64
    }
}

struct VirtioNetDevice {
    common: Region,
    rx: SplitQueue,
    tx: SplitQueue,
    /// Transmit buffers the device is not using.
    tx_free: Vec<u16>,
    mac: [u8; 6],
    _dma_domain: Option<NetDmaDomain>,
}
unsafe impl Send for VirtioNetDevice {}

impl VirtioNetDevice {
    unsafe fn prime_rx(&mut self) {
        for id in 0..self.rx.depth {
            self.rx.descriptor(
                id,
                self.rx.packet_device_address(id),
                PACKET_BYTES as u32,
                DESC_F_WRITE,
            );
            self.rx.push_available(id);
        }
        self.rx.notify();
    }

    unsafe fn transmit(&mut self, frame: &[u8]) -> Result<(), VirtioNetError> {
        if frame.len() + NET_HEADER_BYTES > PACKET_BYTES {
            return Err(VirtioNetError::FrameTooLarge);
        }
        // Collect finished buffers, and wait only when every one is in flight.
        let mut polls = 0usize;
        let id = loop {
            while let Some((id, _)) = self.tx.pop_used() {
                self.tx_free.push(id);
            }
            if let Some(id) = self.tx_free.pop() {
                break id;
            }
            polls += 1;
            if polls >= POLL_LIMIT {
                return Err(VirtioNetError::Timeout);
            }
            core::hint::spin_loop();
        };
        let pointer = self.tx.packet_pointer(id);
        core::ptr::write_bytes(pointer, 0, NET_HEADER_BYTES);
        core::ptr::copy_nonoverlapping(frame.as_ptr(), pointer.add(NET_HEADER_BYTES), frame.len());
        self.tx.descriptor(
            id,
            self.tx.packet_device_address(id),
            (NET_HEADER_BYTES + frame.len()) as u32,
            0,
        );
        self.tx.push_available(id);
        self.tx.notify();
        Ok(())
    }

    unsafe fn receive_batch(&mut self, output: &mut Vec<Vec<u8>>) {
        while let Some((id, length)) = self.rx.pop_used() {
            let length = length as usize;
            if length >= NET_HEADER_BYTES && length <= PACKET_BYTES {
                let payload = core::slice::from_raw_parts(
                    self.rx.packet_pointer(id).add(NET_HEADER_BYTES),
                    length - NET_HEADER_BYTES,
                );
                output.push(payload.to_vec());
            }
            self.rx.descriptor(
                id,
                self.rx.packet_device_address(id),
                PACKET_BYTES as u32,
                DESC_F_WRITE,
            );
            self.rx.push_available(id);
        }
        if !output.is_empty() {
            self.rx.notify();
        }
        RX_USED.store(
            self.rx.ring.pointer.add(self.rx.used_offset + 2) as *mut u16,
            Ordering::Release,
        );
        RX_SEEN.store(self.rx.used_index, Ordering::Release);
    }
}

impl Drop for VirtioNetDevice {
    fn drop(&mut self) {
        unsafe {
            let _ = write_u8(self.common, 20, 0);
        }
    }
}

static DEVICE: Spinlock<Option<VirtioNetDevice>> = Spinlock::new(None);

pub fn available() -> bool {
    DEVICE.lock().is_some()
}
pub fn mac_address() -> Option<[u8; 6]> {
    DEVICE.lock().as_ref().map(|device| device.mac)
}

pub fn transmit(frame: &[u8]) -> Result<(), VirtioNetError> {
    let mut device = DEVICE.lock();
    let device = device.as_mut().ok_or(VirtioNetError::DeviceUnavailable)?;
    unsafe { device.transmit(frame) }
}

/// The device's used index and how much of it was consumed, for the timer.
static RX_USED: AtomicPtr<u16> = AtomicPtr::new(core::ptr::null_mut());
static RX_SEEN: AtomicU16 = AtomicU16::new(0);

pub fn rx_pending() -> bool {
    let used = RX_USED.load(Ordering::Acquire);
    !used.is_null() && unsafe { read_volatile(used) } != RX_SEEN.load(Ordering::Acquire)
}

pub fn poll_receive() {
    let mut frames = Vec::new();
    {
        let mut device = DEVICE.lock();
        if let Some(device) = device.as_mut() {
            unsafe {
                device.receive_batch(&mut frames);
            }
        }
    }
    for frame in frames {
        crate::net::ingest_ethernet(&frame);
    }
}

pub unsafe fn probe() -> Result<bool, VirtioNetError> {
    if DEVICE.lock().is_some() {
        return Ok(true);
    }
    // Modern (0x1041) or transitional (0x1000) virtio-net; both expose the
    // modern capabilities this driver uses (QEMU's default is transitional).
    let Some(function) = pci::find_vendor_device(VIRTIO_VENDOR_ID, VIRTIO_NET_DEVICE_ID)
        .or_else(|| pci::find_vendor_device(VIRTIO_VENDOR_ID, 0x1000))
    else {
        return Ok(false);
    };
    let caps = function
        .capabilities()
        .map_err(|_| VirtioNetError::InvalidCapability)?;
    let mut common = None;
    let mut notify = None;
    let mut device_config = None;
    let mut multiplier = 0u32;
    for cap in caps {
        if cap.id != PCI_CAP_VENDOR_SPECIFIC {
            continue;
        }
        let length = function.read_u8(cap.offset.wrapping_add(2));
        if length < 16 {
            continue;
        }
        let kind = function.read_u8(cap.offset.wrapping_add(3));
        let bar_index = function.read_u8(cap.offset.wrapping_add(4));
        let offset = function.read_u32(cap.offset.wrapping_add(8)) as u64;
        let bytes = function.read_u32(cap.offset.wrapping_add(12)) as u64;
        // Only the regions this driver uses; the ISR and PCI-config-access
        // windows (kinds 3 and 5, the latter zero-length) are not mapped.
        if kind != CAP_COMMON && kind != CAP_NOTIFY && kind != CAP_DEVICE {
            continue;
        }
        let region = map_region(function, bar_index, offset, bytes)?;
        match kind {
            CAP_COMMON => common = Some(region),
            CAP_NOTIFY => {
                if length < 20 {
                    return Err(VirtioNetError::InvalidCapability);
                }
                multiplier = function.read_u32(cap.offset.wrapping_add(16));
                notify = Some(region);
            }
            CAP_DEVICE => device_config = Some(region),
            _ => {}
        }
    }
    let common = common.ok_or(VirtioNetError::MissingCapability)?;
    let notify = notify.ok_or(VirtioNetError::MissingCapability)?;
    if multiplier == 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    let dma_domain = NetDmaDomain::attach(function)?;
    let dma_id = dma_domain.as_ref().map(|domain| domain.id);
    write_u8(common, 20, 0)?;
    let mut polls = 0usize;
    while read_u8(common, 20)? != 0 {
        polls += 1;
        if polls > POLL_LIMIT {
            return Err(VirtioNetError::Timeout);
        }
        core::hint::spin_loop();
    }
    write_u8(common, 20, STATUS_ACK | STATUS_DRIVER)?;
    write_u32(common, 0, 0)?;
    let low = read_u32(common, 4)? as u64;
    write_u32(common, 0, 1)?;
    let high = read_u32(common, 4)? as u64;
    let offered = low | (high << 32);
    let required = F_VERSION_1
        | if dma_id.is_some() {
            F_ACCESS_PLATFORM
        } else {
            0
        };
    if offered & required != required {
        fail(common);
        return Err(VirtioNetError::Unsupported);
    }
    let accepted = required | (offered & F_MAC);
    write_u32(common, 8, 0)?;
    write_u32(common, 12, accepted as u32)?;
    write_u32(common, 8, 1)?;
    write_u32(common, 12, (accepted >> 32) as u32)?;
    write_u8(common, 20, STATUS_ACK | STATUS_DRIVER | STATUS_FEATURES_OK)?;
    if read_u8(common, 20)? & STATUS_FEATURES_OK == 0 {
        fail(common);
        return Err(VirtioNetError::FeatureNegotiation);
    }
    let rx = SplitQueue::new(common, notify, multiplier, RX_QUEUE, dma_id)?;
    let tx = SplitQueue::new(common, notify, multiplier, TX_QUEUE, dma_id)?;
    function.enable_memory_and_bus_mastering();
    let mac = if offered & F_MAC != 0 {
        let config = device_config.ok_or(VirtioNetError::MissingCapability)?;
        if config.length < 6 {
            return Err(VirtioNetError::InvalidCapability);
        }
        let mut mac = [0u8; 6];
        for (index, byte) in mac.iter_mut().enumerate() {
            *byte = read_volatile(config.pointer.add(index));
        }
        mac
    } else {
        [0x02, 0x45, 0x4d, 0x55, 0x52, 0x55]
    };
    write_u8(
        common,
        20,
        STATUS_ACK | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
    )?;
    let mut device = VirtioNetDevice {
        common,
        rx,
        tx,
        mac,
        tx_free: Vec::new(),
        _dma_domain: dma_domain,
    };
    device.tx_free.extend(0..device.tx.depth);
    device.prime_rx();
    crate::net::set_link(mac, true);
    crate::serial_log!(
        "virtio-net: ready mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} DMA={}",
        mac[0],
        mac[1],
        mac[2],
        mac[3],
        mac[4],
        mac[5],
        if dma_id.is_some() {
            "IOMMU-isolated"
        } else {
            "trusted-physical"
        }
    );
    *DEVICE.lock() = Some(device);
    Ok(true)
}

unsafe fn fail(common: Region) {
    if let Ok(status) = read_u8(common, 20) {
        let _ = write_u8(common, 20, status | STATUS_FAILED);
    }
    let _ = write_u8(common, 20, 0);
}

unsafe fn map_region(
    function: PciFunction,
    bar_index: u8,
    offset: u64,
    length: u64,
) -> Result<Region, VirtioNetError> {
    if length == 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    let MemoryBar {
        physical_address,
        size,
        ..
    } = function
        .memory_bar(bar_index)
        .ok_or(VirtioNetError::InvalidBar)?;
    if offset.checked_add(length).is_none_or(|end| end > size) {
        return Err(VirtioNetError::InvalidCapability);
    }
    let pointer = memory::vmm::map_mmio(physical_address + offset, length as usize)
        .map_err(|_| VirtioNetError::MapFailed)?;
    Ok(Region {
        pointer,
        length: length as usize,
    })
}
fn align_up(value: usize, alignment: usize) -> Option<usize> {
    value
        .checked_add(alignment - 1)
        .map(|v| v & !(alignment - 1))
}
unsafe fn read_u8(r: Region, o: usize) -> Result<u8, VirtioNetError> {
    if o >= r.length {
        return Err(VirtioNetError::InvalidCapability);
    }
    Ok(read_volatile(r.pointer.add(o)))
}
unsafe fn read_u16(r: Region, o: usize) -> Result<u16, VirtioNetError> {
    if o.checked_add(2).is_none_or(|e| e > r.length) || o & 1 != 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    Ok(read_volatile(r.pointer.add(o) as *const u16))
}
unsafe fn read_u32(r: Region, o: usize) -> Result<u32, VirtioNetError> {
    if o.checked_add(4).is_none_or(|e| e > r.length) || o & 3 != 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    Ok(read_volatile(r.pointer.add(o) as *const u32))
}
unsafe fn write_u8(r: Region, o: usize, v: u8) -> Result<(), VirtioNetError> {
    if o >= r.length {
        return Err(VirtioNetError::InvalidCapability);
    }
    write_volatile(r.pointer.add(o), v);
    Ok(())
}
unsafe fn write_u16(r: Region, o: usize, v: u16) -> Result<(), VirtioNetError> {
    if o.checked_add(2).is_none_or(|e| e > r.length) || o & 1 != 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    write_volatile(r.pointer.add(o) as *mut u16, v);
    Ok(())
}
unsafe fn write_u32(r: Region, o: usize, v: u32) -> Result<(), VirtioNetError> {
    if o.checked_add(4).is_none_or(|e| e > r.length) || o & 3 != 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    write_volatile(r.pointer.add(o) as *mut u32, v);
    Ok(())
}
unsafe fn write_u64(r: Region, o: usize, v: u64) -> Result<(), VirtioNetError> {
    if o.checked_add(8).is_none_or(|e| e > r.length) || o & 7 != 0 {
        return Err(VirtioNetError::InvalidCapability);
    }
    write_volatile(r.pointer.add(o) as *mut u64, v);
    Ok(())
}

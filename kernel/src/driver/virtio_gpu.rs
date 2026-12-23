//! VirtIO-GPU modern PCI control transport.
//!
//! The backend negotiates VirtIO 1, creates the control virtqueue, discovers an
//! output, and installs a DMA-backed scanout resource. When VirGL is available,
//! validated display primitives are translated into bounded framebuffer clears
//! so the host GPU composes directly into the scanout resource. This uses the
//! baseline VirGL render path and does not depend on optional clear-texture GL
//! extensions that are absent from several macOS virtual GPU providers.

use super::pci::{self, MemoryBar, MsixTable, PciFunction};
use crate::memory::{self, PhysAddr};
use crate::sync::Spinlock;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, AtomicU64, Ordering};

const VIRTIO_VENDOR_ID: u16 = 0x1af4;
const VIRTIO_GPU_DEVICE_ID: u16 = 0x1050;
const PCI_CAP_VENDOR_SPECIFIC: u8 = 0x09;
const VIRTIO_PCI_CAP_COMMON_CFG: u8 = 1;
const VIRTIO_PCI_CAP_NOTIFY_CFG: u8 = 2;

const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;
const FEATURE_VERSION_1: u64 = 1 << 32;
const FEATURE_ACCESS_PLATFORM: u64 = 1 << 33;
const FEATURE_VIRGL: u64 = 1 << 0;
const GPU_FLAG_FENCE: u32 = 1;
const GPU_QUEUE_INTERRUPT_VECTOR: u8 = 48;
const GPU_CONFIG_INTERRUPT_VECTOR: u8 = 49;
const GPU_DMA_DOMAIN_ID: u64 = 1;
const XAPIC_MSI_PAGE: u64 = 0xfee0_0000;
const XAPIC_MSI_PAGE_BYTES: usize = 4096;

const VIRTQ_DESC_F_NEXT: u16 = 1;
const VIRTQ_DESC_F_WRITE: u16 = 2;
const CONTROL_QUEUE: u16 = 0;
const CONTROL_QUEUE_DEPTH: u16 = 64;
const PRESENT_COMMAND_BYTES: usize = 64;
const PRESENT_RESPONSE_BYTES: usize = 24;
// Terminal glyphs expand into many small GPU rectangles. A page-sized command
// buffer forced a synchronous host round-trip every 34 rectangles, turning a
// normal shell repaint into hundreds of VM exits. Keep a large request region
// and a final response page so an ordinary terminal frame is one submission.
const RESPONSE_OFFSET: usize = 1020 * 1024;
const CONTROL_BUFFER_BYTES: usize = 1024 * 1024;
const MAX_VIRGL_FILLS_PER_SUBMIT: usize = (RESPONSE_OFFSET - 32) / (22 * 4);
const GPU_CMD_GET_DISPLAY_INFO: u32 = 0x0100;
const GPU_CMD_RESOURCE_CREATE_2D: u32 = 0x0101;
const GPU_CMD_RESOURCE_UNREF: u32 = 0x0102;
const GPU_CMD_SET_SCANOUT: u32 = 0x0103;
const GPU_CMD_RESOURCE_FLUSH: u32 = 0x0104;
const GPU_CMD_TRANSFER_TO_HOST_2D: u32 = 0x0105;
const GPU_CMD_RESOURCE_ATTACH_BACKING: u32 = 0x0106;
const GPU_CMD_RESOURCE_DETACH_BACKING: u32 = 0x0107;
const GPU_CMD_CTX_CREATE: u32 = 0x0200;
const GPU_CMD_CTX_DESTROY: u32 = 0x0201;
const GPU_CMD_CTX_ATTACH_RESOURCE: u32 = 0x0202;
const GPU_CMD_CTX_DETACH_RESOURCE: u32 = 0x0203;
const GPU_CMD_RESOURCE_CREATE_3D: u32 = 0x0204;
const GPU_CMD_TRANSFER_TO_HOST_3D: u32 = 0x0205;
const GPU_CMD_TRANSFER_FROM_HOST_3D: u32 = 0x0206;
const GPU_CMD_SUBMIT_3D: u32 = 0x0207;
const GPU_RESP_OK_NODATA: u32 = 0x1100;
const GPU_RESP_OK_DISPLAY_INFO: u32 = 0x1101;
const GPU_FORMAT_B8G8R8X8_UNORM: u32 = 2;
const GPU_MAX_SCANOUTS: usize = 16;
const SCANOUT_RESOURCE_ID: u32 = 1;
const VIRGL_PROBE_RESOURCE_ID: u32 = 2;
const VIRGL_PROBE_CONTEXT_ID: u32 = 1;
const VIRGL_COMPOSITOR_CONTEXT_ID: u32 = 2;
const VIRGL_CCMD_BLIT: u32 = 16;
const VIRGL_PALETTE_RESOURCE_ID: u32 = 3;
const VIRGL_PALETTE_WIDTH: u32 = 4096;
const MAX_SCANOUT_BYTES: usize = 256 * 1024 * 1024;
const POLL_LIMIT: usize = 20_000_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VirtioGpuError {
    InvalidCapability,
    MissingCommonConfig,
    MissingNotifyConfig,
    InvalidBar,
    MapFailed,
    UnsupportedDevice,
    FeatureNegotiation,
    QueueUnavailable,
    MissingMsix,
    InterruptConfiguration,
    AllocationFailed,
    Timeout,
    InvalidResponse,
    InvalidRectangle,
    InvalidPixels,
    PresentationFaulted,
    IommuFailure,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VirtioGpuDisplayInfo {
    pub width: u32,
    pub height: u32,
    pub scanout: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct VirtioGpuRect {
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
}

#[derive(Debug, Clone, Copy)]
pub struct VirtioGpuFill {
    pub rect: VirtioGpuRect,
    pub color: u32,
}

impl VirtioGpuRect {
    pub const EMPTY: Self = Self {
        x: 0,
        y: 0,
        width: 0,
        height: 0,
    };

    fn validate(self, width: u32, height: u32) -> Result<Self, VirtioGpuError> {
        if self.width == 0
            || self.height == 0
            || self
                .x
                .checked_add(self.width)
                .is_none_or(|right| right > width)
            || self
                .y
                .checked_add(self.height)
                .is_none_or(|bottom| bottom > height)
        {
            return Err(VirtioGpuError::InvalidRectangle);
        }
        Ok(self)
    }
}

#[derive(Clone, Copy)]
struct CapabilityRegion {
    pointer: *mut u8,
    length: usize,
}

unsafe impl Send for CapabilityRegion {}

struct DmaRegion {
    pointer: *mut u8,
    physical: PhysAddr,
    order: usize,
    bytes: usize,
    device_address: u64,
    dma_domain: Option<u64>,
}

unsafe impl Send for DmaRegion {}

impl DmaRegion {
    unsafe fn new(bytes: usize, dma_domain: Option<u64>) -> Result<Self, VirtioGpuError> {
        if bytes == 0 {
            return Err(VirtioGpuError::AllocationFailed);
        }
        let pages = bytes
            .checked_add(4095)
            .ok_or(VirtioGpuError::AllocationFailed)?
            / 4096;
        let frames = pages
            .checked_next_power_of_two()
            .ok_or(VirtioGpuError::AllocationFailed)?;
        let order = frames.trailing_zeros() as usize;
        let physical =
            memory::pmm::allocate_frame(order).ok_or(VirtioGpuError::AllocationFailed)?;
        let allocated = frames * 4096;
        let pointer = (memory::vmm::get_hhdm_offset() + physical.as_u64()) as *mut u8;
        core::ptr::write_bytes(pointer, 0, allocated);
        let device_address = match dma_domain {
            Some(domain) => match super::iommu::map(domain, physical, allocated) {
                Ok(address) => address,
                Err(_) => {
                    memory::pmm::free_frame(physical, order);
                    return Err(VirtioGpuError::IommuFailure);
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

    fn device_address(&self) -> u64 {
        self.device_address
    }
}

impl Drop for DmaRegion {
    fn drop(&mut self) {
        unsafe {
            if let Some(domain) = self.dma_domain {
                if super::iommu::unmap(domain, self.device_address, self.bytes).is_err() {
                    crate::serial_log!(
                        "virtio-gpu: IOMMU unmap failed; leaking {} DMA bytes fail-safe",
                        self.bytes
                    );
                    return;
                }
            }
            core::ptr::write_bytes(self.pointer, 0, self.bytes);
            memory::pmm::free_frame(self.physical, self.order);
        }
    }
}

struct VirtQueue {
    ring: DmaRegion,
    control: DmaRegion,
    depth: u16,
    available_offset: usize,
    used_offset: usize,
    available_index: u16,
    used_index: u16,
    notify: *mut u16,
    next_fence: u64,
    submitted_fence: u64,
    completed_fence: u64,
    /// When false, the next command is submitted without the fence flag so the
    /// host answers as soon as the command is decoded rather than after the GPU
    /// finishes it. Rayleigh uses this for everything except frame pacing.
    fence_commands: bool,
    last_command_fenced: bool,
    /// A command posted by `post_deferred` whose used-ring entry has not been
    /// consumed yet (0 = none). The shared control buffer holds its response, so
    /// `reap` must run before the buffer is reused.
    deferred_fence: u64,
    deferred_response_bytes: usize,
    /// An unfenced command (a scanout flush) whose response is reaped by the
    /// next command instead of being waited for: QEMU holds a flush until the
    /// host display has drawn it (~one refresh), and the guest need not spin.
    deferred_plain: bool,
    /// The deferred command is a VirGL stream whose sender has moved on: a
    /// failure is logged rather than blamed on whoever sends the next one.
    deferred_submit: bool,
}

unsafe impl Send for VirtQueue {}

impl VirtQueue {
    unsafe fn new(
        common: CapabilityRegion,
        notify_region: CapabilityRegion,
        notify_multiplier: u32,
        msix_vector: u16,
        dma_domain: Option<u64>,
    ) -> Result<Self, VirtioGpuError> {
        write_mmio_u16(common, 22, CONTROL_QUEUE)?;
        let offered = read_mmio_u16(common, 24)?;
        let depth = core::cmp::min(offered, CONTROL_QUEUE_DEPTH);
        if depth < 2 {
            return Err(VirtioGpuError::QueueUnavailable);
        }
        write_mmio_u16(common, 24, depth)?;
        write_mmio_u16(common, 26, msix_vector)?;
        if read_mmio_u16(common, 26)? != msix_vector {
            return Err(VirtioGpuError::InterruptConfiguration);
        }

        let descriptor_bytes = depth as usize * 16;
        let available_offset = descriptor_bytes;
        let available_bytes = 6 + depth as usize * 2;
        let used_offset = align_up(available_offset + available_bytes, 4)
            .ok_or(VirtioGpuError::AllocationFailed)?;
        let used_bytes = 6 + depth as usize * 8;
        let ring_bytes = used_offset
            .checked_add(used_bytes)
            .ok_or(VirtioGpuError::AllocationFailed)?;
        let ring = DmaRegion::new(ring_bytes, dma_domain)?;
        let control = DmaRegion::new(CONTROL_BUFFER_BYTES, dma_domain)?;

        write_mmio_u64(common, 32, ring.device_address())?;
        write_mmio_u64(common, 40, ring.device_address() + available_offset as u64)?;
        write_mmio_u64(common, 48, ring.device_address() + used_offset as u64)?;
        let notify_offset = read_mmio_u16(common, 30)? as usize;
        let byte_offset = notify_offset
            .checked_mul(notify_multiplier as usize)
            .ok_or(VirtioGpuError::InvalidCapability)?;
        if byte_offset
            .checked_add(2)
            .is_none_or(|end| end > notify_region.length)
        {
            return Err(VirtioGpuError::InvalidCapability);
        }
        let notify = notify_region.pointer.add(byte_offset) as *mut u16;
        write_mmio_u16(common, 28, 1)?;
        Ok(Self {
            ring,
            control,
            depth,
            available_offset,
            used_offset,
            available_index: 0,
            used_index: 0,
            notify,
            next_fence: 1,
            submitted_fence: 0,
            completed_fence: 0,
            fence_commands: true,
            last_command_fenced: true,
            deferred_fence: 0,
            deferred_response_bytes: 0,
            deferred_plain: false,
            deferred_submit: false,
        })
    }

    /// Posts the request/response chain and notifies the device without waiting.
    unsafe fn post(
        &mut self,
        request_bytes: usize,
        response_bytes: usize,
    ) -> Result<(), VirtioGpuError> {
        if request_bytes < 24
            || request_bytes > RESPONSE_OFFSET
            || response_bytes < 24
            || RESPONSE_OFFSET
                .checked_add(response_bytes)
                .is_none_or(|end| end > self.control.bytes)
        {
            return Err(VirtioGpuError::InvalidResponse);
        }
        self.reap()?;
        core::ptr::write_bytes(self.control.pointer.add(RESPONSE_OFFSET), 0, response_bytes);
        self.write_descriptor(
            0,
            self.control.device_address(),
            request_bytes as u32,
            VIRTQ_DESC_F_NEXT,
            1,
        );
        self.write_descriptor(
            1,
            self.control.device_address() + RESPONSE_OFFSET as u64,
            response_bytes as u32,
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
        write_volatile(self.notify, CONTROL_QUEUE);

        Ok(())
    }

    /// Whether the device still owns the shared control buffer.
    unsafe fn busy(&self) -> bool {
        (self.deferred_plain || self.deferred_fence != 0)
            && read_volatile(self.ring.pointer.add(self.used_offset + 2) as *const u16)
                != self.used_index.wrapping_add(1)
    }

    /// Consumes the outstanding deferred command, if any.
    unsafe fn reap(&mut self) -> Result<(), VirtioGpuError> {
        if self.deferred_plain {
            self.deferred_plain = false;
            let submit = core::mem::take(&mut self.deferred_submit);
            let response = self.wait_response(24)?;
            let status = read_volatile(response as *const u32);
            if status != GPU_RESP_OK_NODATA {
                if submit {
                    crate::serial_log!("gpu: the host rejected a command stream ({:#x})", status);
                    return Ok(());
                }
                return Err(VirtioGpuError::InvalidResponse);
            }
            return Ok(());
        }
        if self.deferred_fence == 0 {
            return Ok(());
        }
        let response_bytes = self.deferred_response_bytes;
        let fence_id = self.deferred_fence;
        let response = self.wait_response(response_bytes)?;
        self.deferred_fence = 0;
        let flags = read_volatile(response.add(4) as *const u32);
        let got = read_volatile(response.add(8) as *const u64);
        if flags & GPU_FLAG_FENCE == 0 || got != fence_id {
            return Err(VirtioGpuError::InvalidResponse);
        }
        self.completed_fence = got;
        if read_volatile(response as *const u32) != GPU_RESP_OK_NODATA {
            return Err(VirtioGpuError::InvalidResponse);
        }
        Ok(())
    }

    /// Posts a fenced command and returns immediately; the response is reaped
    /// lazily by the next command that touches the control buffer.
    unsafe fn submit_deferred(&mut self, request_bytes: usize) -> Result<(), VirtioGpuError> {
        self.post(request_bytes, 24)?;
        if self.last_command_fenced {
            self.deferred_fence = self.submitted_fence;
            self.deferred_response_bytes = 24;
            Ok(())
        } else {
            let response = self.wait_response(24)?;
            if read_volatile(response as *const u32) != GPU_RESP_OK_NODATA {
                return Err(VirtioGpuError::InvalidResponse);
            }
            Ok(())
        }
    }

    unsafe fn submit(
        &mut self,
        request_bytes: usize,
        response_bytes: usize,
    ) -> Result<*mut u8, VirtioGpuError> {
        self.post(request_bytes, response_bytes)?;
        let response = self.wait_response(response_bytes)?;
        if self.last_command_fenced {
            let flags = read_volatile(response.add(4) as *const u32);
            let fence_id = read_volatile(response.add(8) as *const u64);
            if flags & GPU_FLAG_FENCE == 0 || fence_id != self.submitted_fence {
                return Err(VirtioGpuError::InvalidResponse);
            }
            self.completed_fence = fence_id;
        }
        Ok(response)
    }

    unsafe fn wait_response(&mut self, response_bytes: usize) -> Result<*mut u8, VirtioGpuError> {
        let expected = self.used_index.wrapping_add(1);
        let mut polls = 0usize;
        while read_volatile(self.ring.pointer.add(self.used_offset + 2) as *const u16) != expected {
            core::hint::spin_loop();
            polls += 1;
            if polls == POLL_LIMIT {
                return Err(VirtioGpuError::Timeout);
            }
        }
        fence(Ordering::Acquire);
        let used_slot = self.used_index % self.depth;
        let used_element = self.used_offset + 4 + used_slot as usize * 8;
        let descriptor_id = read_volatile(self.ring.pointer.add(used_element) as *const u32);
        let written = read_volatile(self.ring.pointer.add(used_element + 4) as *const u32) as usize;
        self.used_index = expected;
        if descriptor_id != 0 || written < 24 || written > response_bytes {
            return Err(VirtioGpuError::InvalidResponse);
        }
        let response = self.control.pointer.add(RESPONSE_OFFSET);
        crate::trace::record(
            crate::trace::Event::GpuFence,
            read_volatile(response.add(8) as *const u64),
        );
        Ok(response)
    }

    unsafe fn submit_nodata(&mut self, request_bytes: usize) -> Result<(), VirtioGpuError> {
        let response = self.submit(request_bytes, 24)?;
        if read_volatile(response as *const u32) != GPU_RESP_OK_NODATA {
            return Err(VirtioGpuError::InvalidResponse);
        }
        Ok(())
    }

    /// Submits transfer/flush pairs for several damaged rectangles with one
    /// available-ring update and one device notification. Each command keeps
    /// its own descriptor chain, response buffer, and fence, so the batching
    /// changes transport overhead without weakening completion semantics.
    unsafe fn transfer_and_flush_batch(
        &mut self,
        resource_id: u32,
        rects: &[VirtioGpuRect],
        stride: usize,
    ) -> Result<(), VirtioGpuError> {
        if rects.is_empty() {
            return Ok(());
        }
        self.reap()?;
        let max_rects = (self.depth as usize / 4).max(1);
        if self.depth < 4 {
            for rect in rects.iter().copied() {
                let byte_offset = rect.y as u64 * stride as u64 + rect.x as u64 * 4;
                self.transfer_to_host(resource_id, rect, byte_offset)?;
                self.flush(resource_id, rect)?;
            }
            return Ok(());
        }

        for batch in rects.chunks(max_rects) {
            // Transfers can remain disjoint, but one enclosing flush makes
            // the host update visible with only one flush command.
            let mut flush_rect = batch[0];
            for rect in batch.iter().copied().skip(1) {
                let right = flush_rect
                    .x
                    .saturating_add(flush_rect.width)
                    .max(rect.x.saturating_add(rect.width));
                let bottom = flush_rect
                    .y
                    .saturating_add(flush_rect.height)
                    .max(rect.y.saturating_add(rect.height));
                flush_rect.x = flush_rect.x.min(rect.x);
                flush_rect.y = flush_rect.y.min(rect.y);
                flush_rect.width = right.saturating_sub(flush_rect.x);
                flush_rect.height = bottom.saturating_sub(flush_rect.y);
            }
            let command_count = batch.len() + 1;
            let first_available = self.available_index;
            let first_used = self.used_index;

            for (rect_index, rect) in batch.iter().copied().enumerate() {
                let transfer_offset = rect_index * PRESENT_COMMAND_BYTES;
                let transfer_fence =
                    self.begin_command_at(transfer_offset, GPU_CMD_TRANSFER_TO_HOST_2D, 56);
                self.write_control_rect(transfer_offset + 24, rect);
                self.write_control_u64(
                    transfer_offset + 40,
                    rect.y as u64 * stride as u64 + rect.x as u64 * 4,
                );
                self.write_control_u32(transfer_offset + 48, resource_id);
                self.prepare_present_descriptor(
                    first_available,
                    rect_index,
                    transfer_offset,
                    56,
                    transfer_fence,
                );
            }

            let flush_command = batch.len();
            let flush_offset = flush_command * PRESENT_COMMAND_BYTES;
            let flush_fence = self.begin_command_at(flush_offset, GPU_CMD_RESOURCE_FLUSH, 48);
            self.write_control_rect(flush_offset + 24, flush_rect);
            self.write_control_u32(flush_offset + 40, resource_id);
            self.prepare_present_descriptor(
                first_available,
                flush_command,
                flush_offset,
                48,
                flush_fence,
            );

            self.available_index = first_available.wrapping_add(command_count as u16);
            fence(Ordering::Release);
            write_volatile(
                self.ring.pointer.add(self.available_offset + 2) as *mut u16,
                self.available_index,
            );
            write_volatile(self.notify, CONTROL_QUEUE);

            let expected_used = first_used.wrapping_add(command_count as u16);
            let mut polls = 0usize;
            while read_volatile(self.ring.pointer.add(self.used_offset + 2) as *const u16)
                != expected_used
            {
                core::hint::spin_loop();
                polls += 1;
                if polls == POLL_LIMIT {
                    return Err(VirtioGpuError::Timeout);
                }
            }
            fence(Ordering::Acquire);
            let mut completed_mask = 0u64;
            for completed in 0..command_count {
                let used_slot = first_used.wrapping_add(completed as u16) % self.depth;
                let used_element = self.used_offset + 4 + used_slot as usize * 8;
                let descriptor_id =
                    read_volatile(self.ring.pointer.add(used_element) as *const u32) as usize;
                let written =
                    read_volatile(self.ring.pointer.add(used_element + 4) as *const u32) as usize;
                if descriptor_id >= command_count * 2
                    || descriptor_id & 1 != 0
                    || written < PRESENT_RESPONSE_BYTES
                    || written > PRESENT_RESPONSE_BYTES
                {
                    return Err(VirtioGpuError::InvalidResponse);
                }
                let command = descriptor_id / 2;
                let command_bit = 1u64 << command;
                if completed_mask & command_bit != 0 {
                    return Err(VirtioGpuError::InvalidResponse);
                }
                completed_mask |= command_bit;
                let response_offset = RESPONSE_OFFSET + command * PRESENT_RESPONSE_BYTES;
                let response = self.control.pointer.add(response_offset);
                let expected_fence = read_volatile(
                    self.control
                        .pointer
                        .add(command * PRESENT_COMMAND_BYTES + 8) as *const u64,
                );
                let response_type = read_volatile(response as *const u32);
                let flags = read_volatile(response.add(4) as *const u32);
                let fence_id = read_volatile(response.add(8) as *const u64);
                if response_type != GPU_RESP_OK_NODATA
                    || flags & GPU_FLAG_FENCE == 0
                    || fence_id != expected_fence
                {
                    return Err(VirtioGpuError::InvalidResponse);
                }
                crate::trace::record(crate::trace::Event::GpuFence, fence_id);
            }
            if completed_mask != (1u64 << command_count) - 1 {
                return Err(VirtioGpuError::InvalidResponse);
            }
            self.used_index = expected_used;
            self.completed_fence = self.submitted_fence;
        }
        Ok(())
    }

    unsafe fn prepare_present_descriptor(
        &mut self,
        first_available: u16,
        command: usize,
        request_offset: usize,
        request_bytes: usize,
        fence_id: u64,
    ) {
        let descriptor = command * 2;
        let response_offset = RESPONSE_OFFSET + command * PRESENT_RESPONSE_BYTES;
        core::ptr::write_bytes(
            self.control.pointer.add(response_offset),
            0,
            PRESENT_RESPONSE_BYTES,
        );
        self.write_descriptor(
            descriptor,
            self.control.device_address() + request_offset as u64,
            request_bytes as u32,
            VIRTQ_DESC_F_NEXT,
            (descriptor + 1) as u16,
        );
        self.write_descriptor(
            descriptor + 1,
            self.control.device_address() + response_offset as u64,
            PRESENT_RESPONSE_BYTES as u32,
            VIRTQ_DESC_F_WRITE,
            0,
        );
        let available_slot = first_available.wrapping_add(command as u16) % self.depth;
        write_volatile(
            self.ring
                .pointer
                .add(self.available_offset + 4 + available_slot as usize * 2)
                as *mut u16,
            descriptor as u16,
        );
        debug_assert_eq!(
            read_volatile(self.control.pointer.add(request_offset + 8) as *const u64),
            fence_id,
        );
    }

    unsafe fn begin_command(&mut self, command: u32, request_bytes: usize) {
        self.begin_command_at(0, command, request_bytes);
    }

    unsafe fn begin_command_at(
        &mut self,
        offset: usize,
        command: u32,
        request_bytes: usize,
    ) -> u64 {
        debug_assert!((24..=RESPONSE_OFFSET).contains(&request_bytes));
        debug_assert!(offset + request_bytes <= RESPONSE_OFFSET);
        // The previous deferred response lives in the shared control buffer.
        // A failure is left pending so the following submit reports it.
        let _ = self.reap();
        // The control DMA region is 1 MiB so large VirGL batches fit, but most
        // commands are only tens of bytes. Clearing the entire region here made
        // every 2D transfer and flush write 1 MiB before notifying the device.
        core::ptr::write_bytes(self.control.pointer.add(offset), 0, request_bytes);
        write_volatile(self.control.pointer.add(offset) as *mut u32, command);
        self.last_command_fenced = self.fence_commands;
        if !self.fence_commands {
            return 0;
        }
        write_volatile(
            self.control.pointer.add(offset + 4) as *mut u32,
            GPU_FLAG_FENCE,
        );
        let fence_id = self.next_fence;
        self.next_fence = self.next_fence.wrapping_add(1).max(1);
        self.submitted_fence = fence_id;
        crate::trace::record(crate::trace::Event::GpuSubmit, fence_id);
        write_volatile(self.control.pointer.add(offset + 8) as *mut u64, fence_id);
        fence_id
    }

    unsafe fn begin_context_command(
        &mut self,
        command: u32,
        context_id: u32,
        request_bytes: usize,
    ) {
        self.begin_command(command, request_bytes);
        self.write_control_u32(16, context_id);
    }

    unsafe fn create_context(&mut self, context_id: u32) -> Result<(), VirtioGpuError> {
        self.begin_context_command(GPU_CMD_CTX_CREATE, context_id, 96);
        // nlen, context_init, and debug_name remain zero. A zero context_init
        // selects the device's VirGL command stream.
        self.submit_nodata(96)
    }

    unsafe fn destroy_context(&mut self, context_id: u32) -> Result<(), VirtioGpuError> {
        self.begin_context_command(GPU_CMD_CTX_DESTROY, context_id, 24);
        self.submit_nodata(24)
    }

    unsafe fn context_resource(
        &mut self,
        command: u32,
        context_id: u32,
        resource_id: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_context_command(command, context_id, 32);
        self.write_control_u32(24, resource_id);
        self.submit_nodata(32)
    }

    unsafe fn create_3d_render_target(
        &mut self,
        context_id: u32,
        resource_id: u32,
        width: u32,
        height: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_context_command(GPU_CMD_RESOURCE_CREATE_3D, context_id, 72);
        self.write_control_u32(24, resource_id);
        self.write_control_u32(28, 2); // PIPE_TEXTURE_2D
        self.write_control_u32(32, 1); // VIRGL_FORMAT_B8G8R8A8_UNORM
        self.write_control_u32(36, 2 | 8); // RENDER_TARGET | SAMPLER_VIEW
        self.write_control_u32(40, width);
        self.write_control_u32(44, height);
        self.write_control_u32(48, 1); // depth
        self.write_control_u32(52, 1); // array_size
        self.submit_nodata(72)
    }

    unsafe fn submit_virgl_clear(
        &mut self,
        context_id: u32,
        resource_id: u32,
    ) -> Result<(), VirtioGpuError> {
        const SURFACE_HANDLE: u32 = 1;
        let dwords: [u32; 19] = [
            1 | (8 << 8) | (5 << 16), // CREATE_OBJECT(SURFACE)
            SURFACE_HANDLE,
            resource_id,
            1, // B8G8R8A8_UNORM
            0,
            0,
            5 | (3 << 16), // SET_FRAMEBUFFER_STATE
            1,
            0,
            SURFACE_HANDLE,
            7 | (8 << 16), // CLEAR
            4,             // PIPE_CLEAR_COLOR0
            0x3d4c_cccd,   // 0.05 red
            0x3d99_999a,   // 0.075 green
            0x3e19_999a,   // 0.15 blue
            0x3f80_0000,   // 1.0 alpha
            0,
            0,
            0,
        ];
        let request_bytes = 32 + dwords.len() * 4;
        self.begin_context_command(GPU_CMD_SUBMIT_3D, context_id, request_bytes);
        self.write_control_u32(24, (dwords.len() * 4) as u32);
        for (index, value) in dwords.iter().copied().enumerate() {
            self.write_control_u32(32 + index * 4, value);
        }
        self.submit_nodata(request_bytes)
    }

    unsafe fn submit_virgl_fills(
        &mut self,
        context_id: u32,
        resource_id: u32,
        fills: &[VirtioGpuFill],
    ) -> Result<(), VirtioGpuError> {
        if fills.is_empty() || fills.len() > MAX_VIRGL_FILLS_PER_SUBMIT {
            return Err(VirtioGpuError::InvalidRectangle);
        }
        const DWORDS_PER_FILL: usize = 22;
        let request_bytes = 32 + fills.len() * DWORDS_PER_FILL * 4;
        self.begin_context_command(GPU_CMD_SUBMIT_3D, context_id, request_bytes);
        // Stretch a texel from a resident RGB444 palette over each destination
        // rectangle. VirGL executes these BLITs in the host GPU pipeline; no
        // framebuffer pixels are composed or uploaded by the CPU.
        self.write_control_u32(24, (fills.len() * DWORDS_PER_FILL * 4) as u32);
        let mut offset = 32;
        for fill in fills {
            let rect = fill.rect.validate(u32::MAX, u32::MAX)?;
            let palette_x = (((fill.color >> 20) & 0xf) << 8)
                | (((fill.color >> 12) & 0xf) << 4)
                | ((fill.color >> 4) & 0xf);
            let dwords = [
                VIRGL_CCMD_BLIT | (21 << 16),
                0x0f, // PIPE_MASK_RGBA, nearest filtering
                0,
                0,
                resource_id,
                0,
                1, // VIRGL_FORMAT_B8G8R8A8_UNORM
                rect.x,
                rect.y,
                0,
                rect.width,
                rect.height,
                1,
                VIRGL_PALETTE_RESOURCE_ID,
                0,
                1,
                palette_x,
                0,
                0,
                1,
                1,
                1,
            ];
            for value in dwords {
                self.write_control_u32(offset, value);
                offset += 4;
            }
        }
        debug_assert_eq!(offset, request_bytes);
        self.submit_nodata(request_bytes)
    }

    unsafe fn transfer_to_host_3d(
        &mut self,
        context_id: u32,
        resource_id: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_context_command(GPU_CMD_TRANSFER_TO_HOST_3D, context_id, 72);
        self.write_control_u32(36, VIRGL_PALETTE_WIDTH); // box.w
        self.write_control_u32(40, 1); // box.h
        self.write_control_u32(44, 1); // box.d
        self.write_control_u32(56, resource_id);
        self.write_control_u32(64, VIRGL_PALETTE_WIDTH * 4); // stride
        self.submit_nodata(72)
    }

    unsafe fn transfer_from_host_3d(
        &mut self,
        context_id: u32,
        resource_id: u32,
        width: u32,
        height: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_context_command(GPU_CMD_TRANSFER_FROM_HOST_3D, context_id, 72);
        self.write_control_u32(36, width); // box.w
        self.write_control_u32(40, height); // box.h
        self.write_control_u32(44, 1); // box.d
        self.write_control_u32(56, resource_id);
        self.submit_nodata(72)
    }

    unsafe fn get_display_info(&mut self) -> Result<VirtioGpuDisplayInfo, VirtioGpuError> {
        self.begin_command(GPU_CMD_GET_DISPLAY_INFO, 24);
        let response = self.submit(24, 24 + GPU_MAX_SCANOUTS * 24)?;
        if read_volatile(response as *const u32) != GPU_RESP_OK_DISPLAY_INFO {
            return Err(VirtioGpuError::InvalidResponse);
        }
        for scanout in 0..GPU_MAX_SCANOUTS {
            let mode = response.add(24 + scanout * 24);
            let width = read_volatile(mode.add(8) as *const u32);
            let height = read_volatile(mode.add(12) as *const u32);
            let enabled = read_volatile(mode.add(16) as *const u32);
            if enabled != 0 && width != 0 && height != 0 {
                return Ok(VirtioGpuDisplayInfo {
                    width,
                    height,
                    scanout: scanout as u32,
                });
            }
        }
        Err(VirtioGpuError::InvalidResponse)
    }

    unsafe fn create_2d(
        &mut self,
        resource_id: u32,
        width: u32,
        height: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_RESOURCE_CREATE_2D, 40);
        self.write_control_u32(24, resource_id);
        self.write_control_u32(28, GPU_FORMAT_B8G8R8X8_UNORM);
        self.write_control_u32(32, width);
        self.write_control_u32(36, height);
        self.submit_nodata(40)
    }

    unsafe fn attach_backing(
        &mut self,
        resource_id: u32,
        physical: u64,
        bytes: u32,
    ) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_RESOURCE_ATTACH_BACKING, 48);
        self.write_control_u32(24, resource_id);
        self.write_control_u32(28, 1);
        self.write_control_u64(32, physical);
        self.write_control_u32(40, bytes);
        self.submit_nodata(48)
    }

    unsafe fn set_scanout(
        &mut self,
        scanout: u32,
        resource_id: u32,
        rect: VirtioGpuRect,
    ) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_SET_SCANOUT, 48);
        self.write_control_rect(24, rect);
        self.write_control_u32(40, scanout);
        self.write_control_u32(44, resource_id);
        self.submit_nodata(48)
    }

    unsafe fn transfer_to_host(
        &mut self,
        resource_id: u32,
        rect: VirtioGpuRect,
        byte_offset: u64,
    ) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_TRANSFER_TO_HOST_2D, 56);
        self.write_control_rect(24, rect);
        self.write_control_u64(40, byte_offset);
        self.write_control_u32(48, resource_id);
        self.submit_nodata(56)
    }

    unsafe fn flush(
        &mut self,
        resource_id: u32,
        rect: VirtioGpuRect,
    ) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_RESOURCE_FLUSH, 48);
        self.write_control_rect(24, rect);
        self.write_control_u32(40, resource_id);
        self.submit_nodata(48)
    }

    /// Flush without waiting: the response is reaped by the next command.
    unsafe fn flush_deferred(
        &mut self,
        resource_id: u32,
        rect: VirtioGpuRect,
    ) -> Result<(), VirtioGpuError> {
        let fenced = self.fence_commands;
        self.fence_commands = false;
        self.begin_command(GPU_CMD_RESOURCE_FLUSH, 48);
        self.fence_commands = fenced;
        self.write_control_rect(24, rect);
        self.write_control_u32(40, resource_id);
        self.post(48, 24)?;
        self.deferred_plain = true;
        Ok(())
    }

    unsafe fn detach_backing(&mut self, resource_id: u32) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_RESOURCE_DETACH_BACKING, 32);
        self.write_control_u32(24, resource_id);
        self.submit_nodata(32)
    }

    unsafe fn unref_resource(&mut self, resource_id: u32) -> Result<(), VirtioGpuError> {
        self.begin_command(GPU_CMD_RESOURCE_UNREF, 32);
        self.write_control_u32(24, resource_id);
        self.submit_nodata(32)
    }

    unsafe fn write_control_u32(&mut self, offset: usize, value: u32) {
        debug_assert!(offset + 4 <= RESPONSE_OFFSET && offset & 3 == 0);
        write_volatile(self.control.pointer.add(offset) as *mut u32, value);
    }

    unsafe fn write_control_u64(&mut self, offset: usize, value: u64) {
        debug_assert!(offset + 8 <= RESPONSE_OFFSET && offset & 7 == 0);
        write_volatile(self.control.pointer.add(offset) as *mut u64, value);
    }

    unsafe fn write_control_rect(&mut self, offset: usize, rect: VirtioGpuRect) {
        self.write_control_u32(offset, rect.x);
        self.write_control_u32(offset + 4, rect.y);
        self.write_control_u32(offset + 8, rect.width);
        self.write_control_u32(offset + 12, rect.height);
    }

    unsafe fn write_descriptor(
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

static QUEUE_INTERRUPTS: AtomicU64 = AtomicU64::new(0);
static CONFIG_INTERRUPTS: AtomicU64 = AtomicU64::new(0);

fn gpu_interrupt(vector: u8) {
    match vector {
        GPU_QUEUE_INTERRUPT_VECTOR => {
            QUEUE_INTERRUPTS.fetch_add(1, Ordering::Relaxed);
            IDLE.wake_all();
        }
        GPU_CONFIG_INTERRUPT_VECTOR => {
            CONFIG_INTERRUPTS.fetch_add(1, Ordering::Relaxed);
        }
        _ => {}
    }
}

struct GpuInterruptRoutes;

impl GpuInterruptRoutes {
    fn install() -> Result<Self, VirtioGpuError> {
        crate::driver::irq::register_native(GPU_QUEUE_INTERRUPT_VECTOR, gpu_interrupt)
            .map_err(|_| VirtioGpuError::InterruptConfiguration)?;
        if crate::driver::irq::register_native(GPU_CONFIG_INTERRUPT_VECTOR, gpu_interrupt).is_err()
        {
            crate::driver::irq::unregister_native(GPU_QUEUE_INTERRUPT_VECTOR, gpu_interrupt);
            return Err(VirtioGpuError::InterruptConfiguration);
        }
        Ok(Self)
    }
}

impl Drop for GpuInterruptRoutes {
    fn drop(&mut self) {
        crate::driver::irq::unregister_native(GPU_CONFIG_INTERRUPT_VECTOR, gpu_interrupt);
        crate::driver::irq::unregister_native(GPU_QUEUE_INTERRUPT_VECTOR, gpu_interrupt);
    }
}

/// Owns the GPU's translated-DMA attachment. It is declared after every DMA
/// allocation in `VirtioGpuDevice`, so all mappings are torn down before the
/// endpoint can leave this fail-closed domain.
struct GpuDmaDomain {
    id: u64,
    endpoint: u32,
    msi_iova: u64,
}

impl GpuDmaDomain {
    fn attach(function: PciFunction) -> Result<Option<Self>, VirtioGpuError> {
        if !super::iommu::available() {
            return Ok(None);
        }
        let endpoint = function.requester_id();
        super::iommu::attach_endpoint(GPU_DMA_DOMAIN_ID, endpoint)
            .map_err(|_| VirtioGpuError::IommuFailure)?;
        let msi_iova =
            match super::iommu::map_mmio(GPU_DMA_DOMAIN_ID, XAPIC_MSI_PAGE, XAPIC_MSI_PAGE_BYTES) {
                Ok(address) => address,
                Err(_) => {
                    let _ = super::iommu::detach_endpoint(GPU_DMA_DOMAIN_ID, endpoint);
                    return Err(VirtioGpuError::IommuFailure);
                }
            };
        Ok(Some(Self {
            id: GPU_DMA_DOMAIN_ID,
            endpoint,
            msi_iova,
        }))
    }
}

impl Drop for GpuDmaDomain {
    fn drop(&mut self) {
        if super::iommu::unmap(self.id, self.msi_iova, XAPIC_MSI_PAGE_BYTES).is_err() {
            crate::serial_log!("virtio-gpu: failed to revoke MSI IOVA during teardown");
        }
        if super::iommu::detach_endpoint(self.id, self.endpoint).is_err() {
            crate::serial_log!("virtio-gpu: failed to detach DMA endpoint during teardown");
        }
    }
}

struct VirtioGpuScanout {
    resource_id: u32,
    backing: DmaRegion,
    width: u32,
    height: u32,
    stride: usize,
}

unsafe impl Send for VirtioGpuScanout {}

impl VirtioGpuScanout {
    unsafe fn create(
        queue: &mut VirtQueue,
        display: VirtioGpuDisplayInfo,
        dma_domain: Option<u64>,
    ) -> Result<Self, VirtioGpuError> {
        let stride = (display.width as usize)
            .checked_mul(4)
            .ok_or(VirtioGpuError::AllocationFailed)?;
        let requested_bytes = stride
            .checked_mul(display.height as usize)
            .filter(|bytes| *bytes != 0 && *bytes <= MAX_SCANOUT_BYTES)
            .ok_or(VirtioGpuError::AllocationFailed)?;
        let backing = DmaRegion::new(requested_bytes, dma_domain)?;
        queue.create_2d(SCANOUT_RESOURCE_ID, display.width, display.height)?;
        if let Err(error) = queue.attach_backing(
            SCANOUT_RESOURCE_ID,
            backing.device_address(),
            requested_bytes as u32,
        ) {
            let _ = queue.unref_resource(SCANOUT_RESOURCE_ID);
            return Err(error);
        }
        let full = VirtioGpuRect {
            x: 0,
            y: 0,
            width: display.width,
            height: display.height,
        };
        if let Err(error) = queue.set_scanout(display.scanout, SCANOUT_RESOURCE_ID, full) {
            let _ = queue.detach_backing(SCANOUT_RESOURCE_ID);
            let _ = queue.unref_resource(SCANOUT_RESOURCE_ID);
            return Err(error);
        }
        fence(Ordering::Release);
        if let Err(error) = queue
            .transfer_to_host(SCANOUT_RESOURCE_ID, full, 0)
            .and_then(|_| queue.flush(SCANOUT_RESOURCE_ID, full))
        {
            let _ = queue.set_scanout(display.scanout, 0, full);
            let _ = queue.detach_backing(SCANOUT_RESOURCE_ID);
            let _ = queue.unref_resource(SCANOUT_RESOURCE_ID);
            return Err(error);
        }
        Ok(Self {
            resource_id: SCANOUT_RESOURCE_ID,
            backing,
            width: display.width,
            height: display.height,
            stride,
        })
    }

    unsafe fn present(
        &mut self,
        queue: &mut VirtQueue,
        pixels: &[u32],
        source_stride: usize,
        rects: &[VirtioGpuRect],
    ) -> Result<(), VirtioGpuError> {
        if source_stride < self.width as usize
            || pixels.len()
                < source_stride
                    .checked_mul(self.height as usize)
                    .ok_or(VirtioGpuError::InvalidPixels)?
            || rects.is_empty()
        {
            return Err(VirtioGpuError::InvalidPixels);
        }
        for rect in rects.iter().copied() {
            let rect = rect.validate(self.width, self.height)?;
            for row in rect.y as usize..(rect.y + rect.height) as usize {
                let source_start = row * source_stride + rect.x as usize;
                let destination_start = row * self.stride + rect.x as usize * 4;
                core::ptr::copy_nonoverlapping(
                    pixels.as_ptr().add(source_start) as *const u8,
                    self.backing.pointer.add(destination_start),
                    rect.width as usize * 4,
                );
            }
        }
        fence(Ordering::Release);
        queue.transfer_and_flush_batch(self.resource_id, rects, self.stride)?;
        Ok(())
    }

    unsafe fn destroy(&mut self, queue: &mut VirtQueue, scanout: u32) {
        let full = VirtioGpuRect {
            x: 0,
            y: 0,
            width: self.width,
            height: self.height,
        };
        let _ = queue.set_scanout(scanout, 0, full);
        let _ = queue.detach_backing(self.resource_id);
        let _ = queue.unref_resource(self.resource_id);
    }
}

unsafe fn validate_virgl(
    queue: &mut VirtQueue,
    dma_domain: Option<u64>,
) -> Result<(), VirtioGpuError> {
    const WIDTH: u32 = 64;
    const HEIGHT: u32 = 64;
    let backing = DmaRegion::new((WIDTH * HEIGHT * 4) as usize, dma_domain)?;
    queue.create_context(VIRGL_PROBE_CONTEXT_ID)?;
    let result = (|| {
        queue.create_3d_render_target(
            VIRGL_PROBE_CONTEXT_ID,
            VIRGL_PROBE_RESOURCE_ID,
            WIDTH,
            HEIGHT,
        )?;
        queue.attach_backing(
            VIRGL_PROBE_RESOURCE_ID,
            backing.device_address(),
            WIDTH * HEIGHT * 4,
        )?;
        queue.context_resource(
            GPU_CMD_CTX_ATTACH_RESOURCE,
            VIRGL_PROBE_CONTEXT_ID,
            VIRGL_PROBE_RESOURCE_ID,
        )?;
        queue.submit_virgl_clear(VIRGL_PROBE_CONTEXT_ID, VIRGL_PROBE_RESOURCE_ID)?;
        queue.transfer_from_host_3d(
            VIRGL_PROBE_CONTEXT_ID,
            VIRGL_PROBE_RESOURCE_ID,
            WIDTH,
            HEIGHT,
        )?;
        fence(Ordering::Acquire);
        let rendered =
            (0..64).any(|index| read_volatile(backing.pointer.add(index * 4) as *const u32) != 0);
        if !rendered {
            return Err(VirtioGpuError::InvalidPixels);
        }
        Ok(())
    })();
    let _ = queue.context_resource(
        GPU_CMD_CTX_DETACH_RESOURCE,
        VIRGL_PROBE_CONTEXT_ID,
        VIRGL_PROBE_RESOURCE_ID,
    );
    let _ = queue.detach_backing(VIRGL_PROBE_RESOURCE_ID);
    let _ = queue.unref_resource(VIRGL_PROBE_RESOURCE_ID);
    let _ = queue.destroy_context(VIRGL_PROBE_CONTEXT_ID);
    result
}

struct VirtioGpuDevice {
    _function: PciFunction,
    common: CapabilityRegion,
    queue: VirtQueue,
    display: VirtioGpuDisplayInfo,
    scanout: VirtioGpuScanout,
    _msix: MsixTable,
    _interrupt_routes: GpuInterruptRoutes,
    presentation_faulted: bool,
    presented_frames: u64,
    transferred_rectangles: u64,
    virgl: bool,
    compositor_context: bool,
    _compositor_palette: Option<DmaRegion>,
    gpu_fill_batches: u64,
    gpu_filled_rectangles: u64,
    _dma_domain: Option<GpuDmaDomain>,
}

unsafe impl Send for VirtioGpuDevice {}

static DEVICE: Spinlock<Option<VirtioGpuDevice>> = Spinlock::new(None);

pub unsafe fn probe() -> Result<Option<VirtioGpuDisplayInfo>, VirtioGpuError> {
    if let Some(device) = DEVICE.lock().as_ref() {
        return Ok(Some(device.display));
    }
    let Some(function) = pci::find_vendor_device(VIRTIO_VENDOR_ID, VIRTIO_GPU_DEVICE_ID) else {
        return Ok(None);
    };
    let capabilities = function
        .capabilities()
        .map_err(|_| VirtioGpuError::InvalidCapability)?;
    let mut bars: [Option<MemoryBar>; 6] = [None; 6];
    let mut common = None;
    let mut notify = None;
    let mut notify_multiplier = 0u32;
    for capability in capabilities {
        if capability.id != PCI_CAP_VENDOR_SPECIFIC {
            continue;
        }
        let cap_length = function.read_u8(capability.offset.wrapping_add(2));
        let cfg_type = function.read_u8(capability.offset.wrapping_add(3));
        let bar_index = function.read_u8(capability.offset.wrapping_add(4));
        if !matches!(
            cfg_type,
            VIRTIO_PCI_CAP_COMMON_CFG | VIRTIO_PCI_CAP_NOTIFY_CFG
        ) {
            continue;
        }
        if cap_length < 16 || bar_index >= 6 {
            return Err(VirtioGpuError::InvalidCapability);
        }
        let cap_offset = function.read_u32(capability.offset.wrapping_add(8)) as u64;
        let cap_bytes = function.read_u32(capability.offset.wrapping_add(12)) as u64;
        if cap_bytes == 0 {
            return Err(VirtioGpuError::InvalidCapability);
        }
        let bar = match bars[bar_index as usize] {
            Some(bar) => bar,
            None => {
                let bar = function
                    .memory_bar(bar_index)
                    .ok_or(VirtioGpuError::InvalidBar)?;
                bars[bar_index as usize] = Some(bar);
                bar
            }
        };
        if cap_offset
            .checked_add(cap_bytes)
            .is_none_or(|end| end > bar.size)
        {
            return Err(VirtioGpuError::InvalidCapability);
        }
        let pointer = memory::vmm::map_mmio(bar.physical_address + cap_offset, cap_bytes as usize)
            .map_err(|_| VirtioGpuError::MapFailed)?;
        let region = CapabilityRegion {
            pointer,
            length: cap_bytes as usize,
        };
        match cfg_type {
            VIRTIO_PCI_CAP_COMMON_CFG => common = Some(region),
            VIRTIO_PCI_CAP_NOTIFY_CFG => {
                if cap_length < 20 {
                    return Err(VirtioGpuError::InvalidCapability);
                }
                notify_multiplier = function.read_u32(capability.offset.wrapping_add(16));
                if notify_multiplier == 0 {
                    return Err(VirtioGpuError::InvalidCapability);
                }
                notify = Some(region);
            }
            _ => {}
        }
    }
    let common = common.ok_or(VirtioGpuError::MissingCommonConfig)?;
    let notify = notify.ok_or(VirtioGpuError::MissingNotifyConfig)?;
    function.enable_memory_space();
    let dma_domain = GpuDmaDomain::attach(function)?;
    let mut msix = MsixTable::probe(function)
        .map_err(|_| VirtioGpuError::InterruptConfiguration)?
        .ok_or(VirtioGpuError::MissingMsix)?;
    if msix.entries() < 2 {
        return Err(VirtioGpuError::MissingMsix);
    }
    let interrupt_routes = GpuInterruptRoutes::install()?;
    let destination = crate::interrupts::apic::get_lapic_id();
    msix.program(0, GPU_QUEUE_INTERRUPT_VECTOR, destination)
        .map_err(|_| VirtioGpuError::InterruptConfiguration)?;
    msix.program(1, GPU_CONFIG_INTERRUPT_VECTOR, destination)
        .map_err(|_| VirtioGpuError::InterruptConfiguration)?;
    msix.enable();
    write_mmio_u8(common, 20, 0)?;
    let mut polls = 0usize;
    while read_mmio_u8(common, 20)? != 0 {
        core::hint::spin_loop();
        polls += 1;
        if polls == POLL_LIMIT {
            return Err(VirtioGpuError::Timeout);
        }
    }
    write_mmio_u8(common, 20, STATUS_ACKNOWLEDGE | STATUS_DRIVER)?;
    write_mmio_u32(common, 0, 0)?;
    let low = read_mmio_u32(common, 4)? as u64;
    write_mmio_u32(common, 0, 1)?;
    let high = read_mmio_u32(common, 4)? as u64;
    let features = low | high << 32;
    let required_features = FEATURE_VERSION_1
        | if dma_domain.is_some() {
            FEATURE_ACCESS_PLATFORM
        } else {
            0
        };
    if features & required_features != required_features {
        fail_device(common);
        return Err(VirtioGpuError::UnsupportedDevice);
    }
    let mut virgl = features & FEATURE_VIRGL != 0;
    write_mmio_u32(common, 8, 0)?;
    write_mmio_u32(common, 12, if virgl { FEATURE_VIRGL as u32 } else { 0 })?;
    write_mmio_u32(common, 8, 1)?;
    write_mmio_u32(common, 12, if dma_domain.is_some() { 3 } else { 1 })?;
    write_mmio_u8(
        common,
        20,
        STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK,
    )?;
    if read_mmio_u8(common, 20)? & STATUS_FEATURES_OK == 0 {
        fail_device(common);
        return Err(VirtioGpuError::FeatureNegotiation);
    }
    write_mmio_u16(common, 16, 1)?;
    if read_mmio_u16(common, 16)? != 1 {
        fail_device(common);
        return Err(VirtioGpuError::InterruptConfiguration);
    }
    let dma_domain_id = dma_domain.as_ref().map(|domain| domain.id);
    let queue = match VirtQueue::new(common, notify, notify_multiplier, 0, dma_domain_id) {
        Ok(queue) => queue,
        Err(error) => {
            fail_device(common);
            return Err(error);
        }
    };
    function.enable_memory_and_bus_mastering();
    write_mmio_u8(
        common,
        20,
        STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
    )?;
    let mut queue = queue;
    let display = match queue.get_display_info() {
        Ok(display) => display,
        Err(error) => {
            fail_device(common);
            return Err(error);
        }
    };
    let scanout = match VirtioGpuScanout::create(&mut queue, display, dma_domain_id) {
        Ok(scanout) => scanout,
        Err(error) => {
            fail_device(common);
            return Err(error);
        }
    };
    let mut compositor_context = false;
    let mut compositor_palette = None;
    if virgl {
        match validate_virgl(&mut queue, dma_domain_id) {
            Ok(()) => {
                crate::serial_log!("virtio-gpu: VirGL render-target probe PASS");
                if queue.create_context(VIRGL_COMPOSITOR_CONTEXT_ID).is_ok() {
                    let palette = DmaRegion::new((VIRGL_PALETTE_WIDTH * 4) as usize, dma_domain_id);
                    if let Ok(palette) = palette {
                        for index in 0..VIRGL_PALETTE_WIDTH {
                            let red = ((index >> 8) & 0xf) * 17;
                            let green = ((index >> 4) & 0xf) * 17;
                            let blue = (index & 0xf) * 17;
                            write_volatile(
                                palette.pointer.add(index as usize * 4) as *mut u32,
                                0xff00_0000 | (red << 16) | (green << 8) | blue,
                            );
                        }
                        fence(Ordering::Release);
                        let initialized = queue
                            .context_resource(
                                GPU_CMD_CTX_ATTACH_RESOURCE,
                                VIRGL_COMPOSITOR_CONTEXT_ID,
                                SCANOUT_RESOURCE_ID,
                            )
                            .and_then(|_| {
                                queue.create_3d_render_target(
                                    VIRGL_COMPOSITOR_CONTEXT_ID,
                                    VIRGL_PALETTE_RESOURCE_ID,
                                    VIRGL_PALETTE_WIDTH,
                                    1,
                                )
                            })
                            .and_then(|_| {
                                queue.attach_backing(
                                    VIRGL_PALETTE_RESOURCE_ID,
                                    palette.device_address(),
                                    VIRGL_PALETTE_WIDTH * 4,
                                )
                            })
                            .and_then(|_| {
                                queue.context_resource(
                                    GPU_CMD_CTX_ATTACH_RESOURCE,
                                    VIRGL_COMPOSITOR_CONTEXT_ID,
                                    VIRGL_PALETTE_RESOURCE_ID,
                                )
                            })
                            .and_then(|_| {
                                queue.transfer_to_host_3d(
                                    VIRGL_COMPOSITOR_CONTEXT_ID,
                                    VIRGL_PALETTE_RESOURCE_ID,
                                )
                            });
                        if initialized.is_ok() {
                            compositor_context = true;
                            compositor_palette = Some(palette);
                            crate::serial_log!(
                                "virtio-gpu: GPU-resident RGB444 BLIT compositor online"
                            );
                        }
                    }
                }
                if !compositor_context {
                    let _ = queue.context_resource(
                        GPU_CMD_CTX_DETACH_RESOURCE,
                        VIRGL_COMPOSITOR_CONTEXT_ID,
                        VIRGL_PALETTE_RESOURCE_ID,
                    );
                    let _ = queue.detach_backing(VIRGL_PALETTE_RESOURCE_ID);
                    let _ = queue.unref_resource(VIRGL_PALETTE_RESOURCE_ID);
                    let _ = queue.context_resource(
                        GPU_CMD_CTX_DETACH_RESOURCE,
                        VIRGL_COMPOSITOR_CONTEXT_ID,
                        SCANOUT_RESOURCE_ID,
                    );
                    let _ = queue.destroy_context(VIRGL_COMPOSITOR_CONTEXT_ID);
                    crate::serial_log!("virtio-gpu: VirGL compositor context unavailable");
                }
            }
            Err(error) => {
                crate::serial_log!(
                    "virtio-gpu: VirGL advertised but shader probe failed ({:?}); 3D disabled",
                    error
                );
                virgl = false;
            }
        }
    }
    let device = VirtioGpuDevice {
        _function: function,
        common,
        queue,
        display,
        scanout,
        _msix: msix,
        _interrupt_routes: interrupt_routes,
        presentation_faulted: false,
        presented_frames: 0,
        transferred_rectangles: 0,
        virgl,
        compositor_context,
        _compositor_palette: compositor_palette,
        gpu_fill_batches: 0,
        gpu_filled_rectangles: 0,
        _dma_domain: dma_domain,
    };
    *DEVICE.lock() = Some(device);
    crate::serial_log!(
        "virtio-gpu: resource-backed scanout={} ready {}x{} MSI-X vectors={}/{} fenced DMA={} 3D={}",
        display.scanout,
        display.width,
        display.height,
        GPU_QUEUE_INTERRUPT_VECTOR,
        GPU_CONFIG_INTERRUPT_VECTOR,
        if dma_domain_id.is_some() { "IOMMU-isolated" } else { "trusted-physical" },
        if virgl { "virgl" } else { "unavailable" }
    );
    Ok(Some(display))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VirtioGpuPresentationStats {
    pub ready: bool,
    pub faulted: bool,
    pub iommu_isolated: bool,
    pub accelerated_3d: bool,
    pub frames: u64,
    pub rectangles: u64,
    pub completed_fence: u64,
    pub queue_interrupts: u64,
    pub config_interrupts: u64,
    pub gpu_fill_batches: u64,
    pub gpu_filled_rectangles: u64,
}

pub fn render_fills(fills: &[VirtioGpuFill]) -> Result<bool, VirtioGpuError> {
    if fills.is_empty() {
        return Ok(false);
    }
    let mut devices = DEVICE.lock();
    let Some(device) = devices.as_mut() else {
        return Ok(false);
    };
    if !device.virgl || !device.compositor_context || device.presentation_faulted {
        return Ok(false);
    }
    let mut union = fills[0]
        .rect
        .validate(device.display.width, device.display.height)?;
    for fill in fills {
        let rect = fill
            .rect
            .validate(device.display.width, device.display.height)?;
        let right = union
            .x
            .saturating_add(union.width)
            .max(rect.x.saturating_add(rect.width));
        let bottom = union
            .y
            .saturating_add(union.height)
            .max(rect.y.saturating_add(rect.height));
        union.x = union.x.min(rect.x);
        union.y = union.y.min(rect.y);
        union.width = right - union.x;
        union.height = bottom - union.y;
    }
    for batch in fills.chunks(MAX_VIRGL_FILLS_PER_SUBMIT) {
        unsafe {
            device.queue.submit_virgl_fills(
                VIRGL_COMPOSITOR_CONTEXT_ID,
                device.scanout.resource_id,
                batch,
            )?;
        }
        device.gpu_fill_batches = device.gpu_fill_batches.saturating_add(1);
    }
    unsafe { device.queue.flush(device.scanout.resource_id, union)? };
    device.gpu_filled_rectangles = device
        .gpu_filled_rectangles
        .saturating_add(fills.len() as u64);
    device.presented_frames = device.presented_frames.saturating_add(1);
    Ok(true)
}

pub fn present_regions(
    pixels: &[u32],
    source_width: usize,
    source_height: usize,
    source_stride: usize,
    rects: &[VirtioGpuRect],
) -> Result<bool, VirtioGpuError> {
    let mut devices = DEVICE.lock();
    let Some(device) = devices.as_mut() else {
        return Ok(false);
    };
    if device.presentation_faulted {
        return Err(VirtioGpuError::PresentationFaulted);
    }
    if source_width != device.display.width as usize
        || source_height != device.display.height as usize
    {
        return Err(VirtioGpuError::InvalidPixels);
    }
    let result = unsafe {
        device
            .scanout
            .present(&mut device.queue, pixels, source_stride, rects)
    };
    match result {
        Ok(()) => {
            device.presented_frames = device.presented_frames.saturating_add(1);
            device.transferred_rectangles = device
                .transferred_rectangles
                .saturating_add(rects.len() as u64);
            Ok(true)
        }
        Err(error) => {
            device.presentation_faulted = true;
            Err(error)
        }
    }
}

pub fn presentation_stats() -> VirtioGpuPresentationStats {
    let devices = DEVICE.lock();
    match devices.as_ref() {
        Some(device) => VirtioGpuPresentationStats {
            ready: true,
            faulted: device.presentation_faulted,
            iommu_isolated: device._dma_domain.is_some(),
            accelerated_3d: device.virgl,
            frames: device.presented_frames,
            rectangles: device.transferred_rectangles,
            completed_fence: device.queue.completed_fence,
            queue_interrupts: QUEUE_INTERRUPTS.load(Ordering::Acquire),
            config_interrupts: CONFIG_INTERRUPTS.load(Ordering::Acquire),
            gpu_fill_batches: device.gpu_fill_batches,
            gpu_filled_rectangles: device.gpu_filled_rectangles,
        },
        None => VirtioGpuPresentationStats {
            ready: false,
            faulted: false,
            iommu_isolated: false,
            accelerated_3d: false,
            frames: 0,
            rectangles: 0,
            completed_fence: 0,
            queue_interrupts: 0,
            config_interrupts: 0,
            gpu_fill_batches: 0,
            gpu_filled_rectangles: 0,
        },
    }
}

pub fn display_info() -> Option<VirtioGpuDisplayInfo> {
    DEVICE.lock().as_ref().map(|device| device.display)
}

pub fn negotiated() -> bool {
    DEVICE.lock().as_ref().is_some_and(|device| unsafe {
        read_mmio_u8(device.common, 20).is_ok_and(|status| status & STATUS_DRIVER_OK != 0)
    })
}

impl Drop for VirtioGpuDevice {
    fn drop(&mut self) {
        unsafe {
            if self.compositor_context {
                let _ = self.queue.context_resource(
                    GPU_CMD_CTX_DETACH_RESOURCE,
                    VIRGL_COMPOSITOR_CONTEXT_ID,
                    VIRGL_PALETTE_RESOURCE_ID,
                );
                let _ = self.queue.detach_backing(VIRGL_PALETTE_RESOURCE_ID);
                let _ = self.queue.unref_resource(VIRGL_PALETTE_RESOURCE_ID);
                let _ = self.queue.context_resource(
                    GPU_CMD_CTX_DETACH_RESOURCE,
                    VIRGL_COMPOSITOR_CONTEXT_ID,
                    self.scanout.resource_id,
                );
                let _ = self.queue.destroy_context(VIRGL_COMPOSITOR_CONTEXT_ID);
            }
            self.scanout.destroy(&mut self.queue, self.display.scanout);
            let _ = write_mmio_u8(self.common, 20, 0);
        }
    }
}

unsafe fn fail_device(common: CapabilityRegion) {
    if let Ok(status) = read_mmio_u8(common, 20) {
        let _ = write_mmio_u8(common, 20, status | STATUS_FAILED);
    }
    // A queue allocation may be dropped as probe unwinds. Reset is therefore
    // mandatory after marking failure so the device cannot retain descriptor
    // or backing addresses that the PMM is about to reuse.
    if write_mmio_u8(common, 20, 0).is_ok() {
        for _ in 0..POLL_LIMIT {
            if read_mmio_u8(common, 20).is_ok_and(|status| status == 0) {
                break;
            }
            core::hint::spin_loop();
        }
    }
}

fn align_up(value: usize, alignment: usize) -> Option<usize> {
    value
        .checked_add(alignment - 1)
        .map(|value| value & !(alignment - 1))
}

unsafe fn read_mmio_u8(region: CapabilityRegion, offset: usize) -> Result<u8, VirtioGpuError> {
    if offset >= region.length {
        return Err(VirtioGpuError::InvalidCapability);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u8))
}

unsafe fn read_mmio_u16(region: CapabilityRegion, offset: usize) -> Result<u16, VirtioGpuError> {
    if offset.checked_add(2).is_none_or(|end| end > region.length) || offset & 1 != 0 {
        return Err(VirtioGpuError::InvalidCapability);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u16))
}

unsafe fn read_mmio_u32(region: CapabilityRegion, offset: usize) -> Result<u32, VirtioGpuError> {
    if offset.checked_add(4).is_none_or(|end| end > region.length) || offset & 3 != 0 {
        return Err(VirtioGpuError::InvalidCapability);
    }
    Ok(read_volatile(region.pointer.add(offset) as *const u32))
}

unsafe fn write_mmio_u8(
    region: CapabilityRegion,
    offset: usize,
    value: u8,
) -> Result<(), VirtioGpuError> {
    if offset >= region.length {
        return Err(VirtioGpuError::InvalidCapability);
    }
    write_volatile(region.pointer.add(offset), value);
    Ok(())
}

unsafe fn write_mmio_u16(
    region: CapabilityRegion,
    offset: usize,
    value: u16,
) -> Result<(), VirtioGpuError> {
    if offset.checked_add(2).is_none_or(|end| end > region.length) || offset & 1 != 0 {
        return Err(VirtioGpuError::InvalidCapability);
    }
    write_volatile(region.pointer.add(offset) as *mut u16, value);
    Ok(())
}

unsafe fn write_mmio_u32(
    region: CapabilityRegion,
    offset: usize,
    value: u32,
) -> Result<(), VirtioGpuError> {
    if offset.checked_add(4).is_none_or(|end| end > region.length) || offset & 3 != 0 {
        return Err(VirtioGpuError::InvalidCapability);
    }
    write_volatile(region.pointer.add(offset) as *mut u32, value);
    Ok(())
}

unsafe fn write_mmio_u64(
    region: CapabilityRegion,
    offset: usize,
    value: u64,
) -> Result<(), VirtioGpuError> {
    if offset.checked_add(8).is_none_or(|end| end > region.length) || offset & 7 != 0 {
        return Err(VirtioGpuError::InvalidCapability);
    }
    write_volatile(region.pointer.add(offset) as *mut u64, value);
    Ok(())
}

// ---------------------------------------------------------------------------
// Raw VirGL access for the Rayleigh graphics engine.
//
// Rayleigh owns its own VirGL context, resources and command streams. These
// functions expose exactly the transport operations it needs; validation of
// what a process may name lives in `crate::rayleigh`, never here.
// ---------------------------------------------------------------------------

/// One guest-physical backing range for a host resource.
#[derive(Debug, Clone, Copy)]
pub struct RlBacking {
    pub physical: u64,
    pub bytes: u32,
}

/// Parameters of `VIRTIO_GPU_CMD_RESOURCE_CREATE_3D`.
#[derive(Debug, Clone, Copy)]
pub struct RlResourceDesc {
    pub target: u32,
    pub format: u32,
    pub bind: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub array_size: u32,
    pub last_level: u32,
}

/// A 3D transfer box in texels (bytes for buffers).
#[derive(Debug, Clone, Copy, Default)]
pub struct RlBox {
    pub x: u32,
    pub y: u32,
    pub z: u32,
    pub w: u32,
    pub h: u32,
    pub d: u32,
}

/// Request bytes available for one SUBMIT_3D command stream.
pub const RL_MAX_SUBMIT_DWORDS: usize = (RESPONSE_OFFSET - 64) / 4;

pub fn rl_available() -> bool {
    DEVICE
        .lock()
        .as_ref()
        .is_some_and(|device| device.virgl && !device.presentation_faulted)
}

static IDLE: crate::sleep::EventQueue = crate::sleep::EventQueue::new();

fn busy() -> bool {
    DEVICE
        .lock()
        .as_ref()
        .is_some_and(|device| unsafe { device.queue.busy() })
}

/// If the host is still executing the last command, parks the caller until it
/// is not and has it make its syscall again. Returns whether it parked.
///
/// # Safety
/// `ctx_ptr` must be the live frame of a syscall that has done nothing yet.
pub unsafe fn rl_wait(ctx_ptr: *mut crate::objects::CpuContext) -> bool {
    if !busy() {
        return false;
    }
    // The queue interrupt ends the wait; the timeout only covers its loss.
    crate::sleep::block_and_restart(ctx_ptr, &IDLE, 2_000, || !busy());
    true
}

fn rl_device<R>(
    operation: impl FnOnce(&mut VirtioGpuDevice) -> Result<R, VirtioGpuError>,
) -> Result<R, VirtioGpuError> {
    let mut devices = DEVICE.lock();
    let device = devices.as_mut().ok_or(VirtioGpuError::UnsupportedDevice)?;
    if !device.virgl {
        return Err(VirtioGpuError::UnsupportedDevice);
    }
    device.queue.fence_commands = false;
    let result = operation(device);
    device.queue.fence_commands = true;
    result
}

pub fn rl_create_context(context_id: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe { device.queue.create_context(context_id) })
}

pub fn rl_destroy_context(context_id: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe { device.queue.destroy_context(context_id) })
}

/// Makes an existing resource visible to another context (shared images).
pub fn rl_attach_to_context(context_id: u32, resource_id: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        device
            .queue
            .context_resource(GPU_CMD_CTX_ATTACH_RESOURCE, context_id, resource_id)
    })
}

pub fn rl_detach_from_context(context_id: u32, resource_id: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        device
            .queue
            .context_resource(GPU_CMD_CTX_DETACH_RESOURCE, context_id, resource_id)
    })
}

pub fn rl_create_resource(
    context_id: u32,
    resource_id: u32,
    desc: RlResourceDesc,
) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let queue = &mut device.queue;
        queue.begin_context_command(GPU_CMD_RESOURCE_CREATE_3D, context_id, 72);
        queue.write_control_u32(24, resource_id);
        queue.write_control_u32(28, desc.target);
        queue.write_control_u32(32, desc.format);
        queue.write_control_u32(36, desc.bind);
        queue.write_control_u32(40, desc.width);
        queue.write_control_u32(44, desc.height);
        queue.write_control_u32(48, desc.depth.max(1));
        queue.write_control_u32(52, desc.array_size.max(1));
        queue.write_control_u32(56, desc.last_level);
        queue.write_control_u32(60, 0); // nr_samples
        queue.write_control_u32(64, 0); // flags
        queue.submit_nodata(72)?;
        queue.context_resource(GPU_CMD_CTX_ATTACH_RESOURCE, context_id, resource_id)
    })
}

/// Attaches scatter-gather backing. Addresses are translated through the
/// device's IOMMU domain when one is active.
pub fn rl_attach_backing(resource_id: u32, ranges: &[RlBacking]) -> Result<(), VirtioGpuError> {
    const MAX_ENTRIES: usize = (RESPONSE_OFFSET - 32) / 16;
    if ranges.is_empty() || ranges.len() > MAX_ENTRIES {
        return Err(VirtioGpuError::InvalidPixels);
    }
    rl_device(|device| unsafe {
        let domain = device._dma_domain.as_ref().map(|domain| domain.id);
        let request = 32 + ranges.len() * 16;
        let queue = &mut device.queue;
        queue.begin_command(GPU_CMD_RESOURCE_ATTACH_BACKING, request);
        queue.write_control_u32(24, resource_id);
        queue.write_control_u32(28, ranges.len() as u32);
        for (index, range) in ranges.iter().enumerate() {
            let address = match domain {
                Some(domain) => {
                    super::iommu::map(domain, PhysAddr::new(range.physical), range.bytes as usize)
                        .map_err(|_| VirtioGpuError::IommuFailure)?
                }
                None => range.physical,
            };
            queue.write_control_u64(32 + index * 16, address);
            queue.write_control_u32(40 + index * 16, range.bytes);
        }
        queue.submit_nodata(request)
    })
}

pub fn rl_destroy_resource(context_id: u32, resource_id: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let _ = device
            .queue
            .context_resource(GPU_CMD_CTX_DETACH_RESOURCE, context_id, resource_id);
        let _ = device.queue.detach_backing(resource_id);
        device.queue.unref_resource(resource_id)
    })
}

/// Copies guest backing into the host resource for the given box.
pub fn rl_transfer_to_host(
    context_id: u32,
    resource_id: u32,
    region: RlBox,
    offset: u64,
    stride: u32,
) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let queue = &mut device.queue;
        queue.begin_context_command(GPU_CMD_TRANSFER_TO_HOST_3D, context_id, 72);
        queue.write_control_u32(24, region.x);
        queue.write_control_u32(28, region.y);
        queue.write_control_u32(32, region.z);
        queue.write_control_u32(36, region.w);
        queue.write_control_u32(40, region.h);
        queue.write_control_u32(44, region.d.max(1));
        queue.write_control_u64(48, offset);
        queue.write_control_u32(56, resource_id);
        queue.write_control_u32(60, 0); // level
        queue.write_control_u32(64, stride);
        queue.write_control_u32(68, 0); // layer stride
        queue.submit_nodata(72)
    })
}

/// The inverse of rl_transfer_to_host: copies a host resource region into the
/// guest backing attached to it (screen capture, GPU readback).
pub fn rl_transfer_from_host(
    context_id: u32,
    resource_id: u32,
    region: RlBox,
    offset: u64,
    stride: u32,
) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let queue = &mut device.queue;
        queue.begin_context_command(GPU_CMD_TRANSFER_FROM_HOST_3D, context_id, 72);
        queue.write_control_u32(24, region.x);
        queue.write_control_u32(28, region.y);
        queue.write_control_u32(32, region.z);
        queue.write_control_u32(36, region.w);
        queue.write_control_u32(40, region.h);
        queue.write_control_u32(44, region.d.max(1));
        queue.write_control_u64(48, offset);
        queue.write_control_u32(56, resource_id);
        queue.write_control_u32(60, 0); // level
        queue.write_control_u32(64, stride);
        queue.write_control_u32(68, 0); // layer stride
        queue.submit_nodata(72)
    })
}

/// Deferred reaping of the frame-pacing no-op measured slower (QEMU queues the
/// next flush behind the outstanding fence), so it is off by default.
const DEFER_FENCED_NOOP: bool = false;

/// Submits one VirGL command stream. `fenced` waits for host GPU completion.
pub fn rl_submit(context_id: u32, dwords: &[u32], fenced: bool) -> Result<(), VirtioGpuError> {
    if dwords.is_empty() || dwords.len() > RL_MAX_SUBMIT_DWORDS {
        return Err(VirtioGpuError::InvalidPixels);
    }
    rl_device(|device| unsafe {
        let queue = &mut device.queue;
        queue.fence_commands = fenced;
        let request = 32 + dwords.len() * 4;
        queue.begin_context_command(GPU_CMD_SUBMIT_3D, context_id, request);
        queue.write_control_u32(24, (dwords.len() * 4) as u32);
        core::ptr::copy_nonoverlapping(
            dwords.as_ptr(),
            queue.control.pointer.add(32) as *mut u32,
            dwords.len(),
        );
        fence(Ordering::Release);
        if DEFER_FENCED_NOOP && fenced && dwords.len() <= 1 {
            // The frame-pacing no-op: do not spin on the host fence timer; the
            // next control command reaps the completion.
            queue.submit_deferred(request)
        } else if !fenced {
            // The host renders while the sender carries on. Whoever needs the
            // device next sleeps in `rl_wait` until it is free.
            queue.post(request, 24)?;
            queue.deferred_plain = true;
            queue.deferred_submit = true;
            Ok(())
        } else {
            queue.submit_nodata(request)
        }
    })
}

/// Points the display at a Rayleigh render target and shows `rect` of it.
pub fn rl_set_scanout(resource_id: u32, width: u32, height: u32) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let scanout = device.display.scanout;
        device.queue.set_scanout(
            scanout,
            resource_id,
            VirtioGpuRect {
                x: 0,
                y: 0,
                width,
                height,
            },
        )
    })
}

pub fn rl_flush(resource_id: u32, rect: VirtioGpuRect) -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        device.queue.flush_deferred(resource_id, rect)?;
        device.presented_frames = device.presented_frames.saturating_add(1);
        Ok(())
    })
}

/// Restores the legacy 2D scanout (used if Rayleigh's owner disappears).
pub fn rl_restore_legacy_scanout() -> Result<(), VirtioGpuError> {
    rl_device(|device| unsafe {
        let scanout = device.display.scanout;
        let rect = VirtioGpuRect {
            x: 0,
            y: 0,
            width: device.display.width,
            height: device.display.height,
        };
        let resource = device.scanout.resource_id;
        device.queue.set_scanout(scanout, resource, rect)?;
        device.queue.flush(resource, rect)
    })
}

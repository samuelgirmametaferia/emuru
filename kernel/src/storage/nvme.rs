//! Native NVMe transport for the typed block layer.
//!
//! The first production path uses one polling I/O queue. Polling keeps early
//! boot deterministic and avoids pretending interrupt routing is complete;
//! the queue/register/DMA protocol is otherwise the real NVMe hardware path.

use crate::scheduler::cycles_per_us;
use crate::scheduler::executor::read_tsc;
use crate::driver::pci;
use crate::memory::{self, PhysAddr};
use crate::objects::{
    BlockDeviceObject, BlockError, BlockGeometry, BlockTransport, ExternalBlockProvider,
};
use alloc::boxed::Box;
use core::arch::asm;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, Ordering};

const NVME_CLASS: u8 = 0x01;
const NVME_SUBCLASS: u8 = 0x08;
const NVME_PROGIF: u8 = 0x02;
const REG_CAP: usize = 0x00;
const REG_CC: usize = 0x14;
const REG_CSTS: usize = 0x1c;
const REG_AQA: usize = 0x24;
const REG_ASQ: usize = 0x28;
const REG_ACQ: usize = 0x30;
const DOORBELL_BASE: usize = 0x1000;
const ADMIN_IDENTIFY: u8 = 0x06;
const ADMIN_CREATE_IO_SQ: u8 = 0x01;
const ADMIN_CREATE_IO_CQ: u8 = 0x05;
const NVM_FLUSH: u8 = 0x00;
const NVM_WRITE: u8 = 0x01;
const NVM_READ: u8 = 0x02;
const PAGE_SIZE: usize = 4096;
const QUEUE_DEPTH: u16 = 64;
const BOUNCE_SIZE: usize = 128 * 1024;
/// How long one command may take. A flush waits for the medium itself, and a
/// busy disk can hold it for many seconds.
const COMMAND_TIMEOUT_US: u64 = 30_000_000;

/// The time stamp `us` microseconds from now.
fn deadline(us: u64) -> u64 {
    read_tsc().saturating_add(us.saturating_mul(cycles_per_us().max(1)))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NvmeError {
    NotFound,
    InvalidBar,
    MapFailed,
    UnsupportedController,
    OutOfMemory,
    Timeout,
    CommandFailed(u16),
    InvalidNamespace,
    TransferTooLarge,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct NvmeCommand {
    cdw0: u32,
    nsid: u32,
    reserved2: [u32; 2],
    metadata: u64,
    prp1: u64,
    prp2: u64,
    cdw10: u32,
    cdw11: u32,
    cdw12: u32,
    cdw13: u32,
    cdw14: u32,
    cdw15: u32,
}

impl NvmeCommand {
    fn new(opcode: u8) -> Self {
        let mut command: Self = unsafe { core::mem::zeroed() };
        command.cdw0 = opcode as u32;
        command
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct NvmeCompletion {
    result: u32,
    reserved: u32,
    sq_head: u16,
    sq_id: u16,
    cid: u16,
    status: u16,
}

struct DmaRegion {
    physical: PhysAddr,
    pointer: *mut u8,
    order: usize,
    allocated: usize,
}

unsafe impl Send for DmaRegion {}

impl DmaRegion {
    unsafe fn new(bytes: usize) -> Result<Self, NvmeError> {
        if bytes == 0 {
            return Err(NvmeError::OutOfMemory);
        }
        let pages = bytes.div_ceil(PAGE_SIZE);
        let frames = pages
            .checked_next_power_of_two()
            .ok_or(NvmeError::OutOfMemory)?;
        let order = frames.trailing_zeros() as usize;
        let physical = memory::pmm::allocate_frame(order).ok_or(NvmeError::OutOfMemory)?;
        let allocated = frames * PAGE_SIZE;
        let pointer = (physical.as_u64() + memory::vmm::get_hhdm_offset()) as *mut u8;
        core::ptr::write_bytes(pointer, 0, allocated);
        Ok(Self {
            physical,
            pointer,
            order,
            allocated,
        })
    }

    fn physical(&self) -> u64 {
        self.physical.as_u64()
    }

    unsafe fn clear(&mut self) {
        core::ptr::write_bytes(self.pointer, 0, self.allocated);
    }
}

impl Drop for DmaRegion {
    fn drop(&mut self) {
        unsafe {
            core::ptr::write_bytes(self.pointer, 0, self.allocated);
            memory::pmm::free_frame(self.physical, self.order);
        }
    }
}

struct NvmeQueue {
    qid: u16,
    depth: u16,
    sq: DmaRegion,
    cq: DmaRegion,
    sq_tail: u16,
    cq_head: u16,
    phase: bool,
    next_cid: u16,
}

impl NvmeQueue {
    unsafe fn new(qid: u16, depth: u16) -> Result<Self, NvmeError> {
        if depth < 2
            || depth as usize * core::mem::size_of::<NvmeCommand>() > PAGE_SIZE
            || depth as usize * core::mem::size_of::<NvmeCompletion>() > PAGE_SIZE
        {
            return Err(NvmeError::UnsupportedController);
        }
        Ok(Self {
            qid,
            depth,
            sq: DmaRegion::new(PAGE_SIZE)?,
            cq: DmaRegion::new(PAGE_SIZE)?,
            sq_tail: 0,
            cq_head: 0,
            phase: true,
            next_cid: 1,
        })
    }

    unsafe fn submit(
        &mut self,
        mmio: *mut u8,
        doorbell_stride: usize,
        mut command: NvmeCommand,
    ) -> Result<NvmeCompletion, NvmeError> {
        let cid = self.next_cid;
        self.next_cid = self.next_cid.wrapping_add(1).max(1);
        command.cdw0 = (command.cdw0 & 0xffff) | (cid as u32) << 16;
        let sq = self.sq.pointer as *mut NvmeCommand;
        write_volatile(sq.add(self.sq_tail as usize), command);
        fence(Ordering::Release);
        self.sq_tail = (self.sq_tail + 1) % self.depth;
        mmio_write32(
            mmio,
            DOORBELL_BASE + (2 * self.qid as usize) * doorbell_stride,
            self.sq_tail as u32,
        );

        let completion_ptr = (self.cq.pointer as *const NvmeCompletion).add(self.cq_head as usize);
        let mut completion = None;
        let limit = deadline(COMMAND_TIMEOUT_US);
        loop {
            let status = read_volatile(core::ptr::addr_of!((*completion_ptr).status));
            if (status & 1 != 0) == self.phase {
                fence(Ordering::Acquire);
                completion = Some(read_volatile(completion_ptr));
                break;
            }
            if read_tsc() > limit {
                break;
            }
            asm!("pause", options(nomem, nostack, preserves_flags));
        }
        let completion = completion.ok_or(NvmeError::Timeout)?;
        if completion.cid != cid {
            return Err(NvmeError::CommandFailed(completion.status));
        }
        self.cq_head += 1;
        if self.cq_head == self.depth {
            self.cq_head = 0;
            self.phase = !self.phase;
        }
        mmio_write32(
            mmio,
            DOORBELL_BASE + (2 * self.qid as usize + 1) * doorbell_stride,
            self.cq_head as u32,
        );
        let status_code = (completion.status >> 1) & 0x07ff;
        if status_code != 0 {
            return Err(NvmeError::CommandFailed(completion.status));
        }
        Ok(completion)
    }
}

struct NvmeController {
    mmio: *mut u8,
    doorbell_stride: usize,
    ready_us: u64,
    admin: NvmeQueue,
    io: NvmeQueue,
    bounce: DmaRegion,
    prp_list: DmaRegion,
}

unsafe impl Send for NvmeController {}

impl NvmeController {
    unsafe fn initialize() -> Result<(Self, u32, u32, u32, u64), NvmeError> {
        let function =
            pci::find_class(NVME_CLASS, NVME_SUBCLASS, NVME_PROGIF).ok_or(NvmeError::NotFound)?;
        let bar = function.memory_bar(0).ok_or(NvmeError::InvalidBar)?;
        if bar.size < 0x2000 || bar.size > 16 * 1024 * 1024 {
            return Err(NvmeError::InvalidBar);
        }
        let mmio = memory::vmm::map_mmio(bar.physical_address, bar.size as usize)
            .map_err(|_| NvmeError::MapFailed)?;
        function.enable_memory_and_bus_mastering();
        let cap = mmio_read64(mmio, REG_CAP);
        let minimum_page_shift = 12 + ((cap >> 48) & 0x0f) as usize;
        let supports_nvm = ((cap >> 37) & 1) != 0;
        if minimum_page_shift != 12 || !supports_nvm {
            return Err(NvmeError::UnsupportedController);
        }
        let max_queue_entries = ((cap & 0xffff) + 1) as u16;
        let depth = core::cmp::min(QUEUE_DEPTH, max_queue_entries);
        let doorbell_stride = 4usize << ((cap >> 32) & 0x0f);
        let timeout_units = core::cmp::max(1, (cap >> 24) & 0xff);
        let ready_us = timeout_units * 500_000; // CAP.TO counts half seconds

        mmio_write32(mmio, REG_CC, mmio_read32(mmio, REG_CC) & !1);
        wait_ready(mmio, false, ready_us)?;
        let admin = NvmeQueue::new(0, depth)?;
        let io = NvmeQueue::new(1, depth)?;
        let bounce = DmaRegion::new(BOUNCE_SIZE)?;
        let prp_list = DmaRegion::new(PAGE_SIZE)?;
        mmio_write32(
            mmio,
            REG_AQA,
            ((depth as u32 - 1) << 16) | (depth as u32 - 1),
        );
        mmio_write64(mmio, REG_ASQ, admin.sq.physical());
        mmio_write64(mmio, REG_ACQ, admin.cq.physical());
        // IOSQES=6 (64 bytes), IOCQES=4 (16 bytes), MPS=0 (4 KiB),
        // CSS=0 (NVM command set), EN=1.
        mmio_write32(mmio, REG_CC, (6 << 16) | (4 << 20) | 1);
        wait_ready(mmio, true, ready_us)?;

        let mut controller = Self {
            mmio,
            doorbell_stride,
            ready_us,
            admin,
            io,
            bounce,
            prp_list,
        };
        let mdts = controller.identify_controller()?;
        let namespace_id = controller.first_active_namespace()?;
        let (logical_block_size, block_count) = controller.identify_namespace(namespace_id)?;
        controller.create_io_queues()?;
        let controller_limit = if mdts == 0 {
            BOUNCE_SIZE
        } else {
            1usize.checked_shl(12 + mdts as u32).unwrap_or(usize::MAX)
        };
        let transfer_bytes = core::cmp::min(BOUNCE_SIZE, controller_limit);
        let max_transfer_blocks = transfer_bytes / logical_block_size as usize;
        if max_transfer_blocks == 0 {
            return Err(NvmeError::InvalidNamespace);
        }
        crate::serial_log!(
            "nvme: {:02x}:{:02x}.{} vendor={:04x} device={:04x} nsid={} blocks={} lba={} queue={} max_io={}KiB",
            function.address.bus,
            function.address.device,
            function.address.function,
            function.vendor_id,
            function.device_id,
            namespace_id,
            block_count,
            logical_block_size,
            depth,
            transfer_bytes / 1024
        );
        Ok((
            controller,
            namespace_id,
            logical_block_size,
            max_transfer_blocks as u32,
            block_count,
        ))
    }

    unsafe fn identify_controller(&mut self) -> Result<u8, NvmeError> {
        self.bounce.clear();
        let mut command = NvmeCommand::new(ADMIN_IDENTIFY);
        command.prp1 = self.bounce.physical();
        command.cdw10 = 1;
        self.admin
            .submit(self.mmio, self.doorbell_stride, command)?;
        Ok(read_volatile(self.bounce.pointer.add(77)))
    }

    unsafe fn first_active_namespace(&mut self) -> Result<u32, NvmeError> {
        self.bounce.clear();
        let mut command = NvmeCommand::new(ADMIN_IDENTIFY);
        command.prp1 = self.bounce.physical();
        command.cdw10 = 2;
        self.admin
            .submit(self.mmio, self.doorbell_stride, command)?;
        let namespace_id = read_volatile(self.bounce.pointer as *const u32);
        if namespace_id == 0 {
            Err(NvmeError::InvalidNamespace)
        } else {
            Ok(namespace_id)
        }
    }

    unsafe fn identify_namespace(&mut self, namespace_id: u32) -> Result<(u32, u64), NvmeError> {
        self.bounce.clear();
        let mut command = NvmeCommand::new(ADMIN_IDENTIFY);
        command.nsid = namespace_id;
        command.prp1 = self.bounce.physical();
        command.cdw10 = 0;
        self.admin
            .submit(self.mmio, self.doorbell_stride, command)?;
        let block_count = read_volatile(self.bounce.pointer as *const u64);
        let flbas = read_volatile(self.bounce.pointer.add(26));
        let format = (flbas & 0x0f) as usize;
        let lbaf = self.bounce.pointer.add(128 + format * 4);
        let block_shift = read_volatile(lbaf.add(2));
        let logical_block_size = 1u32
            .checked_shl(block_shift as u32)
            .ok_or(NvmeError::InvalidNamespace)?;
        if block_count < 16
            || logical_block_size < 512
            || logical_block_size > 65_536
            || !logical_block_size.is_power_of_two()
        {
            return Err(NvmeError::InvalidNamespace);
        }
        Ok((logical_block_size, block_count))
    }

    unsafe fn create_io_queues(&mut self) -> Result<(), NvmeError> {
        let mut completion = NvmeCommand::new(ADMIN_CREATE_IO_CQ);
        completion.prp1 = self.io.cq.physical();
        completion.cdw10 = ((self.io.depth as u32 - 1) << 16) | self.io.qid as u32;
        completion.cdw11 = 1; // physically contiguous, interrupt disabled
        self.admin.submit(
            self.mmio,
            self.doorbell_stride,
            completion,
        )?;
        let mut submission = NvmeCommand::new(ADMIN_CREATE_IO_SQ);
        submission.prp1 = self.io.sq.physical();
        submission.cdw10 = ((self.io.depth as u32 - 1) << 16) | self.io.qid as u32;
        submission.cdw11 = 1 | (self.io.qid as u32) << 16;
        self.admin.submit(
            self.mmio,
            self.doorbell_stride,
            submission,
        )?;
        Ok(())
    }

    unsafe fn prepare_prps(&mut self, bytes: usize) -> Result<(u64, u64), NvmeError> {
        if bytes == 0 || bytes > BOUNCE_SIZE {
            return Err(NvmeError::TransferTooLarge);
        }
        let pages = bytes.div_ceil(PAGE_SIZE);
        let prp1 = self.bounce.physical();
        if pages == 1 {
            return Ok((prp1, 0));
        }
        if pages == 2 {
            return Ok((prp1, prp1 + PAGE_SIZE as u64));
        }
        self.prp_list.clear();
        let list = self.prp_list.pointer as *mut u64;
        for index in 1..pages {
            write_volatile(list.add(index - 1), prp1 + (index * PAGE_SIZE) as u64);
        }
        Ok((prp1, self.prp_list.physical()))
    }

    unsafe fn transfer(
        &mut self,
        namespace_id: u32,
        logical_block_size: u32,
        write: bool,
        lba: u64,
        buffer: *mut u8,
        length: usize,
    ) -> Result<(), NvmeError> {
        if buffer.is_null()
            || length == 0
            || length % logical_block_size as usize != 0
            || length > BOUNCE_SIZE
        {
            return Err(NvmeError::TransferTooLarge);
        }
        let blocks = length / logical_block_size as usize;
        if blocks == 0 || blocks > 65_536 {
            return Err(NvmeError::TransferTooLarge);
        }
        if write {
            core::ptr::copy_nonoverlapping(buffer as *const u8, self.bounce.pointer, length);
            fence(Ordering::Release);
        }
        let (prp1, prp2) = self.prepare_prps(length)?;
        let mut command = NvmeCommand::new(if write { NVM_WRITE } else { NVM_READ });
        command.nsid = namespace_id;
        command.prp1 = prp1;
        command.prp2 = prp2;
        command.cdw10 = lba as u32;
        command.cdw11 = (lba >> 32) as u32;
        command.cdw12 = blocks as u32 - 1;
        self.io
            .submit(self.mmio, self.doorbell_stride, command)?;
        if !write {
            fence(Ordering::Acquire);
            core::ptr::copy_nonoverlapping(self.bounce.pointer, buffer, length);
        }
        Ok(())
    }

    unsafe fn flush(&mut self, namespace_id: u32) -> Result<(), NvmeError> {
        let mut command = NvmeCommand::new(NVM_FLUSH);
        command.nsid = namespace_id;
        self.io
            .submit(self.mmio, self.doorbell_stride, command)?;
        Ok(())
    }
}

impl Drop for NvmeController {
    fn drop(&mut self) {
        unsafe {
            mmio_write32(self.mmio, REG_CC, mmio_read32(self.mmio, REG_CC) & !1);
            let _ = wait_ready(self.mmio, false, self.ready_us / 4);
        }
    }
}

struct NvmeNamespace {
    controller: NvmeController,
    namespace_id: u32,
    logical_block_size: u32,
}

unsafe fn provider_read(context: *mut (), lba: u64, output: &mut [u8]) -> Result<(), BlockError> {
    let namespace = &mut *(context as *mut NvmeNamespace);
    namespace
        .controller
        .transfer(
            namespace.namespace_id,
            namespace.logical_block_size,
            false,
            lba,
            output.as_mut_ptr(),
            output.len(),
        )
        .map_err(map_block_error)
}

unsafe fn provider_write(context: *mut (), lba: u64, input: &[u8]) -> Result<(), BlockError> {
    let namespace = &mut *(context as *mut NvmeNamespace);
    namespace
        .controller
        .transfer(
            namespace.namespace_id,
            namespace.logical_block_size,
            true,
            lba,
            input.as_ptr() as *mut u8,
            input.len(),
        )
        .map_err(map_block_error)
}

unsafe fn provider_flush(context: *mut ()) -> Result<(), BlockError> {
    let namespace = &mut *(context as *mut NvmeNamespace);
    namespace
        .controller
        .flush(namespace.namespace_id)
        .map_err(map_block_error)
}

unsafe fn provider_discard(_context: *mut (), _lba: u64, _blocks: u64) -> Result<(), BlockError> {
    Err(BlockError::Unsupported)
}

unsafe fn provider_destroy(context: *mut ()) {
    if !context.is_null() {
        drop(Box::from_raw(context as *mut NvmeNamespace));
    }
}

fn map_block_error(error: NvmeError) -> BlockError {
    crate::serial_log!("nvme: transfer failed: {:?}", error);
    match error {
        NvmeError::TransferTooLarge => BlockError::TransferTooLarge,
        NvmeError::OutOfMemory => BlockError::OutOfMemory,
        _ => BlockError::DeviceUnavailable,
    }
}

/// Finds the first active NVM namespace and exposes it as a typed block object.
pub unsafe fn discover_first_namespace() -> Result<BlockDeviceObject, NvmeError> {
    let (controller, namespace_id, logical_block_size, max_transfer_blocks, block_count) =
        NvmeController::initialize()?;
    let namespace = Box::new(NvmeNamespace {
        controller,
        namespace_id,
        logical_block_size,
    });
    let context = Box::into_raw(namespace) as *mut ();
    let geometry = BlockGeometry {
        logical_block_size,
        physical_block_size: logical_block_size,
        block_count,
        max_transfer_blocks,
        optimal_transfer_blocks: core::cmp::max(
            1,
            (128 * 1024 / logical_block_size as usize) as u32,
        ),
        removable: false,
        supports_flush: true,
        supports_discard: false,
    };
    BlockDeviceObject::new_external(
        geometry,
        BlockTransport::Nvme,
        false,
        ExternalBlockProvider {
            context,
            read: provider_read,
            write: provider_write,
            flush: provider_flush,
            discard: provider_discard,
            destroy: Some(provider_destroy),
        },
    )
    .map_err(|_| {
        provider_destroy(context);
        NvmeError::InvalidNamespace
    })
}

unsafe fn wait_ready(mmio: *mut u8, ready: bool, timeout_us: u64) -> Result<(), NvmeError> {
    let limit = deadline(timeout_us);
    while read_tsc() <= limit {
        if (mmio_read32(mmio, REG_CSTS) & 1 != 0) == ready {
            return Ok(());
        }
        asm!("pause", options(nomem, nostack, preserves_flags));
    }
    Err(NvmeError::Timeout)
}

unsafe fn mmio_read32(base: *mut u8, offset: usize) -> u32 {
    read_volatile(base.add(offset) as *const u32)
}

unsafe fn mmio_write32(base: *mut u8, offset: usize, value: u32) {
    write_volatile(base.add(offset) as *mut u32, value);
}

unsafe fn mmio_read64(base: *mut u8, offset: usize) -> u64 {
    read_volatile(base.add(offset) as *const u64)
}

unsafe fn mmio_write64(base: *mut u8, offset: usize, value: u64) {
    write_volatile(base.add(offset) as *mut u64, value);
}

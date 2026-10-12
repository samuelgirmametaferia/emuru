//! Typed storage objects shared by the driver and filesystem layers.
//!
//! A block object owns geometry and transport state, but never grants access by
//! possession alone. Callers still need a capability for the volume above it.

use crate::objects::EmuruObject;
use crate::sync::IrqSafeSpinlock;
use alloc::sync::Arc;
use alloc::vec::Vec;

pub const TYPE_ID_BLOCK_DEVICE: u16 = 0x0105;
pub const TYPE_ID_VOLUME: u16 = 0x0600;
pub const TYPE_ID_FS_NODE: u16 = 0x0601;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum BlockTransport {
    Memory = 0,
    Nvme = 1,
    Ahci = 2,
    UsbMassStorage = 3,
    Virtio = 4,
    Network = 5,
    Other = 255,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum BlockDeviceState {
    Active = 1,
    Quiesced = 2,
    Faulted = 3,
    Removed = 4,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BlockGeometry {
    pub logical_block_size: u32,
    pub physical_block_size: u32,
    pub block_count: u64,
    pub max_transfer_blocks: u32,
    pub optimal_transfer_blocks: u32,
    pub removable: bool,
    pub supports_flush: bool,
    pub supports_discard: bool,
}

impl BlockGeometry {
    pub fn validate(self) -> Result<Self, BlockError> {
        if self.logical_block_size < 512
            || self.logical_block_size > 65_536
            || !self.logical_block_size.is_power_of_two()
            || self.physical_block_size < self.logical_block_size
            || !self.physical_block_size.is_power_of_two()
            || self.physical_block_size % self.logical_block_size != 0
            || self.block_count < 16
            || self.max_transfer_blocks == 0
            || self.optimal_transfer_blocks == 0
        {
            return Err(BlockError::InvalidGeometry);
        }
        // Perform the calculation at 128 bits so even geometries larger than
        // the CPU address space are represented without overflow.
        let _capacity_bytes = self.block_count as u128 * self.logical_block_size as u128;
        Ok(self)
    }

    pub const fn capacity_bytes(self) -> u128 {
        self.block_count as u128 * self.logical_block_size as u128
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BlockError {
    InvalidGeometry,
    InvalidRange,
    InvalidBuffer,
    TransferTooLarge,
    ReadOnly,
    Unsupported,
    DeviceUnavailable,
    MediaChanged,
    QueueFull,
    UnknownRequest,
    InjectedFailure,
    OutOfMemory,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BlockFault {
    None,
    FailNextRead,
    FailNextWrite,
    FailNextFlush,
}

/// Native providers let a controller adapter expose block I/O without putting
/// hardware details in the filesystem. A USB mass-storage adapter and an NVMe
/// adapter implement the same callbacks. The context and callbacks are chosen
/// by trusted kernel registration code, never by a WASM driver.
#[derive(Clone, Copy)]
pub struct ExternalBlockProvider {
    pub context: *mut (),
    pub read: unsafe fn(*mut (), u64, &mut [u8]) -> Result<(), BlockError>,
    pub write: unsafe fn(*mut (), u64, &[u8]) -> Result<(), BlockError>,
    pub flush: unsafe fn(*mut ()) -> Result<(), BlockError>,
    pub discard: unsafe fn(*mut (), u64, u64) -> Result<(), BlockError>,
    pub destroy: Option<unsafe fn(*mut ())>,
}

unsafe impl Send for ExternalBlockProvider {}
unsafe impl Sync for ExternalBlockProvider {}

enum BlockBackend {
    Ram(Vec<u8>),
    External(ExternalBlockProvider),
    /// A bounded view over another block object. This is the native partition
    /// primitive: the filesystem sees an ordinary block object while every
    /// request is range-checked and translated before it reaches the disk.
    Slice {
        parent: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
        first_parent_lba: u64,
        parent_blocks_per_block: u32,
    },
}

/// A typed, lifecycle-aware block device. Filesystems call this object rather
/// than communicating with PCI, USB, DMA, or WASM drivers directly.
pub struct BlockDeviceObject {
    geometry: BlockGeometry,
    transport: BlockTransport,
    state: BlockDeviceState,
    media_generation: u64,
    read_only: bool,
    backend: BlockBackend,
    fault: BlockFault,
    completed_write_sequence: u64,
    durable_write_sequence: u64,
}

unsafe impl Send for BlockDeviceObject {}
unsafe impl Sync for BlockDeviceObject {}

impl core::fmt::Debug for BlockDeviceObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("BlockDeviceObject")
            .field("geometry", &self.geometry)
            .field("transport", &self.transport)
            .field("state", &self.state)
            .field("media_generation", &self.media_generation)
            .field("read_only", &self.read_only)
            .finish()
    }
}

impl BlockDeviceObject {
    pub fn new_ram(block_size: u32, block_count: u64, removable: bool) -> Result<Self, BlockError> {
        let geometry = BlockGeometry {
            logical_block_size: block_size,
            physical_block_size: block_size,
            block_count,
            max_transfer_blocks: 1024,
            optimal_transfer_blocks: 32,
            removable,
            supports_flush: true,
            supports_discard: true,
        }
        .validate()?;
        let bytes =
            usize::try_from(geometry.capacity_bytes()).map_err(|_| BlockError::OutOfMemory)?;
        let mut storage = Vec::new();
        storage
            .try_reserve_exact(bytes)
            .map_err(|_| BlockError::OutOfMemory)?;
        storage.resize(bytes, 0);
        Ok(Self::from_backend(
            geometry,
            BlockTransport::Memory,
            false,
            BlockBackend::Ram(storage),
        ))
    }

    /// Registers a controller adapter. The same path is used by USB mass
    /// storage, NVMe, AHCI, virtio-blk, and future transports.
    ///
    /// # Safety
    /// The provider context and callbacks must remain valid until this object is
    /// destroyed, serialize their own controller access, and obey the geometry.
    pub unsafe fn new_external(
        geometry: BlockGeometry,
        transport: BlockTransport,
        read_only: bool,
        provider: ExternalBlockProvider,
    ) -> Result<Self, BlockError> {
        Ok(Self::from_backend(
            geometry.validate()?,
            transport,
            read_only,
            BlockBackend::External(provider),
        ))
    }

    /// Creates a checked block-object view over a region of `parent`.
    ///
    /// `first_parent_lba` and `parent_block_count` use the parent's logical
    /// blocks. `logical_block_size` may coalesce adjacent parent blocks (for
    /// example a 512-byte NVMe namespace into 4 KiB ObjectFS blocks), but may
    /// never split a hardware block.
    pub fn new_slice(
        parent: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
        first_parent_lba: u64,
        parent_block_count: u64,
        logical_block_size: u32,
        read_only: bool,
    ) -> Result<Self, BlockError> {
        let (parent_geometry, transport) = {
            let parent = parent.lock();
            (parent.geometry(), parent.transport())
        };
        if logical_block_size < parent_geometry.logical_block_size
            || logical_block_size % parent_geometry.logical_block_size != 0
        {
            return Err(BlockError::InvalidGeometry);
        }
        let ratio = logical_block_size / parent_geometry.logical_block_size;
        let end = first_parent_lba
            .checked_add(parent_block_count)
            .ok_or(BlockError::InvalidRange)?;
        if parent_block_count == 0
            || end > parent_geometry.block_count
            || first_parent_lba % ratio as u64 != 0
            || parent_block_count % ratio as u64 != 0
        {
            return Err(BlockError::InvalidRange);
        }
        let max_transfer_blocks = core::cmp::max(
            1,
            parent_geometry.max_transfer_blocks / ratio,
        );
        let optimal_transfer_blocks = core::cmp::max(
            1,
            parent_geometry.optimal_transfer_blocks / ratio,
        );
        let geometry = BlockGeometry {
            logical_block_size,
            physical_block_size: core::cmp::max(
                logical_block_size,
                parent_geometry.physical_block_size,
            ),
            block_count: parent_block_count / ratio as u64,
            max_transfer_blocks,
            optimal_transfer_blocks,
            removable: parent_geometry.removable,
            supports_flush: parent_geometry.supports_flush,
            supports_discard: parent_geometry.supports_discard,
        }
        .validate()?;
        Ok(Self::from_backend(
            geometry,
            transport,
            read_only,
            BlockBackend::Slice {
                parent,
                first_parent_lba,
                parent_blocks_per_block: ratio,
            },
        ))
    }

    fn from_backend(
        geometry: BlockGeometry,
        transport: BlockTransport,
        read_only: bool,
        backend: BlockBackend,
    ) -> Self {
        Self {
            geometry,
            transport,
            state: BlockDeviceState::Active,
            media_generation: 1,
            read_only,
            backend,
            fault: BlockFault::None,
            completed_write_sequence: 0,
            durable_write_sequence: 0,
        }
    }

    pub const fn geometry(&self) -> BlockGeometry {
        self.geometry
    }
    pub const fn transport(&self) -> BlockTransport {
        self.transport
    }
    pub const fn state(&self) -> BlockDeviceState {
        self.state
    }
    pub const fn media_generation(&self) -> u64 {
        self.media_generation
    }
    pub const fn completed_write_sequence(&self) -> u64 {
        self.completed_write_sequence
    }
    pub const fn durable_write_sequence(&self) -> u64 {
        self.durable_write_sequence
    }

    pub fn inject_fault(&mut self, fault: BlockFault) {
        self.fault = fault;
    }

    pub fn quiesce(&mut self) -> bool {
        if self.state != BlockDeviceState::Active {
            return false;
        }
        self.state = BlockDeviceState::Quiesced;
        true
    }

    pub fn resume(&mut self) -> bool {
        if self.state != BlockDeviceState::Quiesced {
            return false;
        }
        self.state = BlockDeviceState::Active;
        true
    }

    pub fn fault(&mut self) {
        if self.state != BlockDeviceState::Removed {
            self.state = BlockDeviceState::Faulted;
        }
    }

    /// Removable media changes advance a generation. Queued commands bearing
    /// the old generation are then rejected instead of reaching a new disk.
    pub fn replace_media(&mut self) -> Result<u64, BlockError> {
        if !self.geometry.removable {
            return Err(BlockError::Unsupported);
        }
        self.media_generation = self.media_generation.wrapping_add(1).max(1);
        self.state = BlockDeviceState::Active;
        Ok(self.media_generation)
    }

    pub fn remove(&mut self) {
        self.state = BlockDeviceState::Removed;
        if self.geometry.removable {
            self.media_generation = self.media_generation.wrapping_add(1).max(1);
        }
    }

    #[inline]
    fn checked_range(&self, lba: u64, bytes: usize) -> Result<usize, BlockError> {
        if self.state != BlockDeviceState::Active {
            return Err(BlockError::DeviceUnavailable);
        }
        let block_size = self.geometry.logical_block_size as usize;
        if bytes == 0 || bytes % block_size != 0 {
            return Err(BlockError::InvalidBuffer);
        }
        let blocks = bytes / block_size;
        if blocks > self.geometry.max_transfer_blocks as usize {
            return Err(BlockError::TransferTooLarge);
        }
        let end = lba
            .checked_add(blocks as u64)
            .ok_or(BlockError::InvalidRange)?;
        if end > self.geometry.block_count {
            return Err(BlockError::InvalidRange);
        }
        usize::try_from(lba as u128 * block_size as u128).map_err(|_| BlockError::InvalidRange)
    }

    pub fn read_blocks(
        &mut self,
        media_generation: u64,
        lba: u64,
        output: &mut [u8],
    ) -> Result<(), BlockError> {
        if media_generation != self.media_generation {
            return Err(BlockError::MediaChanged);
        }
        let offset = self.checked_range(lba, output.len())?;
        if self.fault == BlockFault::FailNextRead {
            self.fault = BlockFault::None;
            return Err(BlockError::InjectedFailure);
        }
        match &mut self.backend {
            BlockBackend::Ram(storage) => {
                output.copy_from_slice(&storage[offset..offset + output.len()]);
                Ok(())
            }
            BlockBackend::External(provider) => unsafe {
                (provider.read)(provider.context, lba, output)
            },
            BlockBackend::Slice {
                parent,
                first_parent_lba,
                parent_blocks_per_block,
            } => {
                let parent_lba = lba
                    .checked_mul(*parent_blocks_per_block as u64)
                    .and_then(|relative| first_parent_lba.checked_add(relative))
                    .ok_or(BlockError::InvalidRange)?;
                let mut parent = parent.lock();
                let generation = parent.media_generation();
                parent.read_blocks(generation, parent_lba, output)
            }
        }
    }

    pub fn write_blocks(
        &mut self,
        media_generation: u64,
        lba: u64,
        input: &[u8],
    ) -> Result<u64, BlockError> {
        if media_generation != self.media_generation {
            return Err(BlockError::MediaChanged);
        }
        if self.read_only {
            return Err(BlockError::ReadOnly);
        }
        let offset = self.checked_range(lba, input.len())?;
        if self.fault == BlockFault::FailNextWrite {
            self.fault = BlockFault::None;
            return Err(BlockError::InjectedFailure);
        }
        match &mut self.backend {
            BlockBackend::Ram(storage) => {
                storage[offset..offset + input.len()].copy_from_slice(input);
            }
            BlockBackend::External(provider) => unsafe {
                (provider.write)(provider.context, lba, input)?;
            },
            BlockBackend::Slice {
                parent,
                first_parent_lba,
                parent_blocks_per_block,
            } => {
                let parent_lba = lba
                    .checked_mul(*parent_blocks_per_block as u64)
                    .and_then(|relative| first_parent_lba.checked_add(relative))
                    .ok_or(BlockError::InvalidRange)?;
                let mut parent = parent.lock();
                let generation = parent.media_generation();
                parent.write_blocks(generation, parent_lba, input)?;
            }
        }
        self.completed_write_sequence = self.completed_write_sequence.wrapping_add(1).max(1);
        Ok(self.completed_write_sequence)
    }

    /// Makes all writes completed before this call durable. The returned
    /// sequence is the exact barrier point used by filesystem commits.
    pub fn flush(&mut self, media_generation: u64) -> Result<u64, BlockError> {
        if media_generation != self.media_generation {
            return Err(BlockError::MediaChanged);
        }
        if self.state != BlockDeviceState::Active {
            return Err(BlockError::DeviceUnavailable);
        }
        if self.fault == BlockFault::FailNextFlush {
            self.fault = BlockFault::None;
            return Err(BlockError::InjectedFailure);
        }
        if !self.geometry.supports_flush {
            return Err(BlockError::Unsupported);
        }
        match &mut self.backend {
            BlockBackend::External(provider) => unsafe {
                (provider.flush)(provider.context)?;
            },
            BlockBackend::Slice { parent, .. } => {
                let mut parent = parent.lock();
                let generation = parent.media_generation();
                parent.flush(generation)?;
            }
            BlockBackend::Ram(_) => {}
        }
        self.durable_write_sequence = self.completed_write_sequence;
        Ok(self.durable_write_sequence)
    }

    pub fn discard(
        &mut self,
        media_generation: u64,
        lba: u64,
        blocks: u64,
    ) -> Result<(), BlockError> {
        if media_generation != self.media_generation {
            return Err(BlockError::MediaChanged);
        }
        if !self.geometry.supports_discard {
            return Err(BlockError::Unsupported);
        }
        let bytes_u128 = blocks as u128 * self.geometry.logical_block_size as u128;
        let bytes = usize::try_from(bytes_u128).map_err(|_| BlockError::InvalidRange)?;
        let offset = self.checked_range(lba, bytes)?;
        match &mut self.backend {
            BlockBackend::Ram(storage) => storage[offset..offset + bytes].fill(0),
            BlockBackend::External(provider) => unsafe {
                (provider.discard)(provider.context, lba, blocks)?
            },
            BlockBackend::Slice {
                parent,
                first_parent_lba,
                parent_blocks_per_block,
            } => {
                let parent_lba = lba
                    .checked_mul(*parent_blocks_per_block as u64)
                    .and_then(|relative| first_parent_lba.checked_add(relative))
                    .ok_or(BlockError::InvalidRange)?;
                let parent_blocks = blocks
                    .checked_mul(*parent_blocks_per_block as u64)
                    .ok_or(BlockError::InvalidRange)?;
                let mut parent = parent.lock();
                let generation = parent.media_generation();
                parent.discard(generation, parent_lba, parent_blocks)?;
            }
        }
        Ok(())
    }
}

impl EmuruObject for BlockDeviceObject {
    const TYPE_ID: u16 = TYPE_ID_BLOCK_DEVICE;

    fn destroy(&mut self) {
        self.remove();
        match &mut self.backend {
            BlockBackend::Ram(storage) => {
                storage.fill(0);
                storage.clear();
            }
            BlockBackend::External(provider) => {
                if let Some(destroy) = provider.destroy.take() {
                    unsafe { destroy(provider.context) };
                    provider.context = core::ptr::null_mut();
                }
            }
            BlockBackend::Slice { .. } => {}
        }
    }
}

/// Kernel object representing a mounted filesystem authority boundary.
#[derive(Debug)]
pub struct VolumeObject {
    pub uuid: [u8; 16],
    pub generation: u64,
    pub read_only: bool,
    active: bool,
}

impl VolumeObject {
    pub const fn new(uuid: [u8; 16]) -> Self {
        Self {
            uuid,
            generation: 1,
            read_only: false,
            active: true,
        }
    }
}

impl EmuruObject for VolumeObject {
    const TYPE_ID: u16 = TYPE_ID_VOLUME;
    fn destroy(&mut self) {
        self.active = false;
        self.read_only = true;
    }
}

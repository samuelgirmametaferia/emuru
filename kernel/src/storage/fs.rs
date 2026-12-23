//! Emuru Object Filesystem (EOF) core.
//!
//! The current format is a small, complete vertical slice: immutable object
//! identifiers, capability-checked operations, copy-on-write file data,
//! checksums, authenticated-encryption hooks, reflinks, metadata-only moves,
//! online defragmentation, mirrored superblocks, and dual append-only journals
//! with atomic live-state checkpoints.

use crate::objects::{
    AccessDenial, AccessRequest, BlockDeviceObject, BlockError, CapabilitySpace, CapabilityToken,
    EmuruHandle, PrincipalId, Rights, TYPE_ID_VOLUME,
};
use crate::storage::checksum::crc32c;
use crate::storage::crypto::{CryptoError, VolumeCrypto};
use crate::storage::extent::{Extent, ExtentAllocator, ExtentError};
use alloc::collections::{BTreeMap, BTreeSet};
use alloc::vec;
use alloc::vec::Vec;

pub const RIGHT_FS_READ: u64 = 1 << 0;
pub const RIGHT_FS_WRITE: u64 = 1 << 1;
pub const RIGHT_FS_CREATE: u64 = 1 << 2;
pub const RIGHT_FS_DELETE: u64 = 1 << 3;
pub const RIGHT_FS_MOVE: u64 = 1 << 4;
pub const RIGHT_FS_DEFRAGMENT: u64 = 1 << 5;
pub const RIGHT_FS_ADMIN: u64 = 1 << 6;
pub const RIGHT_FS_ALL: u64 = RIGHT_FS_READ
    | RIGHT_FS_WRITE
    | RIGHT_FS_CREATE
    | RIGHT_FS_DELETE
    | RIGHT_FS_MOVE
    | RIGHT_FS_DEFRAGMENT
    | RIGHT_FS_ADMIN;

const SUPER_MAGIC: &[u8; 8] = b"EMURUFS1";
const RECORD_MAGIC: &[u8; 8] = b"EMUOBJR1";
const FORMAT_VERSION: u32 = 2;
const RECORD_HEADER_BYTES: usize = 32;
const SUPER_CRC_OFFSET: usize = 12;
const FLAG_ENCRYPTED: u32 = 1;

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub struct ObjectId {
    pub high: u64,
    pub low: u64,
}

impl ObjectId {
    pub const ROOT: Self = Self { high: 0, low: 1 };
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum ObjectKind {
    Directory = 1,
    File = 2,
}

impl ObjectKind {
    fn decode(value: u8) -> Result<Self, FsError> {
        match value {
            1 => Ok(Self::Directory),
            2 => Ok(Self::File),
            _ => Err(FsError::CorruptMetadata),
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct FsAccess {
    pub token: CapabilityToken,
    pub subject: PrincipalId,
    pub context: u64,
}

#[derive(Debug, Clone, Copy)]
pub struct CreateSpec<'name> {
    pub parent: ObjectId,
    pub name: &'name [u8],
    pub kind: ObjectKind,
}

#[derive(Debug, Clone, Copy)]
pub struct FormatOptions {
    /// Explicit total reservation for two equal journal banks. The kernel
    /// never guesses this durability/performance tradeoff for the caller.
    pub journal_blocks: u64,
    pub encrypted: bool,
    pub max_name_bytes: u16,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FsError {
    Block(BlockError),
    Extent(ExtentError),
    Crypto(CryptoError),
    Denied(AccessDenial),
    WrongAuthorityObject,
    InvalidFormat,
    UnsupportedFormat,
    CorruptSuperblock,
    CorruptMetadata,
    JournalFull,
    CommitUncertain,
    ReadOnly,
    NotFound,
    AlreadyExists,
    NotDirectory,
    NotFile,
    DirectoryNotEmpty,
    InvalidName,
    InvalidMove,
    EmptyTransaction,
    TransactionLimit,
    ObjectIdExhausted,
    FileTooLarge,
    EncryptionMismatch,
}

impl From<BlockError> for FsError {
    fn from(value: BlockError) -> Self {
        Self::Block(value)
    }
}
impl From<ExtentError> for FsError {
    fn from(value: ExtentError) -> Self {
        Self::Extent(value)
    }
}
impl From<CryptoError> for FsError {
    fn from(value: CryptoError) -> Self {
        Self::Crypto(value)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct BlockIntegrity {
    physical_block: u64,
    transaction: u64,
    checksum: u32,
    tag: [u8; 16],
}

/// Plaintext of blocks that were already decrypted and authenticated.
///
/// Direct-mapped and keyed by everything that identifies one write of one
/// block: its place, its transaction and its authentication tag. A rewrite
/// changes the key, so entries are never invalidated, only displaced.
struct VerifiedCache {
    keys: Vec<(u64, u64, [u8; 16])>,
    data: Vec<u8>,
    block: usize,
}

const VERIFIED_CACHE_BYTES: usize = 16 << 20;

impl VerifiedCache {
    const fn new() -> Self {
        Self {
            keys: Vec::new(),
            data: Vec::new(),
            block: 0,
        }
    }

    fn holds(&self, slot: usize, entry: &BlockIntegrity) -> bool {
        self.keys[slot] == (entry.physical_block, entry.transaction, entry.tag)
    }

    /// Fills `output` if every block is present; touches nothing otherwise.
    fn copy_run(&self, entries: &[BlockIntegrity], block: usize, output: &mut [u8]) -> bool {
        if self.keys.is_empty()
            || self.block != block
            || !entries
                .iter()
                .all(|e| self.holds(e.physical_block as usize % self.keys.len(), e))
        {
            return false;
        }
        for (entry, target) in entries.iter().zip(output.chunks_exact_mut(block)) {
            let at = entry.physical_block as usize % self.keys.len() * block;
            target.copy_from_slice(&self.data[at..at + block]);
        }
        true
    }

    fn insert(&mut self, entry: &BlockIntegrity, plaintext: &[u8]) {
        if self.keys.is_empty() {
            let count = VERIFIED_CACHE_BYTES / plaintext.len();
            // A machine too small for the cache simply runs without it.
            if self.keys.try_reserve_exact(count).is_err()
                || self
                    .data
                    .try_reserve_exact(count * plaintext.len())
                    .is_err()
            {
                self.keys = Vec::new();
                return;
            }
            self.block = plaintext.len();
            // No block has this address, so an empty slot matches nothing.
            self.keys.resize(count, (u64::MAX, 0, [0; 16]));
            self.data.resize(count * plaintext.len(), 0);
        }
        let slot = entry.physical_block as usize % self.keys.len();
        self.keys[slot] = (entry.physical_block, entry.transaction, entry.tag);
        self.data[slot * self.block..(slot + 1) * self.block].copy_from_slice(plaintext);
    }
}

#[derive(Debug, Clone)]
struct FsNode {
    id: ObjectId,
    parent: Option<ObjectId>,
    name: Vec<u8>,
    kind: ObjectKind,
    generation: u64,
    size: u64,
    extents: Vec<Extent>,
    integrity: Vec<BlockIntegrity>,
}

#[derive(Debug, Clone, Default)]
pub struct FsCheck {
    pub objects: u64,
    pub files: u64,
    pub directories: u64,
    pub blocks: u64,
    pub extents: u64,
    pub fragmented: u64,
    pub corrupt: Vec<ObjectId>,
    pub orphans: Vec<ObjectId>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DirectoryEntry {
    pub id: ObjectId,
    pub kind: ObjectKind,
    pub name: Vec<u8>,
    pub size: u64,
    pub generation: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FsStats {
    pub total_blocks: u64,
    pub free_blocks: u64,
    pub object_count: u64,
    pub transaction: u64,
    pub log_blocks_used: u64,
    pub log_blocks_total: u64,
    pub active_journal_bank: u8,
    pub checkpoints: u64,
    /// Basis points: 10_000 means all free space except the largest extent is
    /// fragmented; zero means one free extent.
    pub fragmentation: u32,
}

#[derive(Debug, Clone, Copy)]
struct Superblock {
    uuid: [u8; 16],
    flags: u32,
    block_size: u32,
    block_count: u64,
    journal_blocks: u64,
    log_tail: u64,
    generation: u64,
    next_object_low: u64,
    active_journal_bank: u8,
    max_name_bytes: u16,
    checkpoint_count: u64,
}

pub struct ObjectFileSystem {
    device: BlockDeviceObject,
    media_generation: u64,
    volume_object: EmuruHandle,
    uuid: [u8; 16],
    crypto: VolumeCrypto,
    encrypted: bool,
    max_name_bytes: u16,
    journal_blocks: u64,
    active_journal_bank: u8,
    log_tail: u64,
    checkpoint_count: u64,
    generation: u64,
    next_object_low: u64,
    read_only: bool,
    nodes: BTreeMap<ObjectId, FsNode>,
    directory: BTreeMap<(ObjectId, Vec<u8>), ObjectId>,
    allocator: ExtentAllocator,
    extent_references: BTreeMap<Extent, u32>,
    verified: VerifiedCache,
    /// Set while checking the volume: reads go to the device.
    verify_media: bool,
}

impl ObjectFileSystem {
    /// Distinguishes a blank partition from an existing/corrupt filesystem
    /// without consuming the block object. Callers may format only the former;
    /// corruption must fail closed instead of silently destroying data.
    pub fn probe(device: &mut BlockDeviceObject) -> Result<bool, FsError> {
        let geometry = device.geometry();
        if geometry.logical_block_size < 4096 || geometry.block_count < 2 {
            return Err(FsError::InvalidFormat);
        }
        let generation = device.media_generation();
        let mut first = vec![0u8; geometry.logical_block_size as usize];
        let mut second = vec![0u8; geometry.logical_block_size as usize];
        device.read_blocks(generation, 0, &mut first)?;
        device.read_blocks(generation, 1, &mut second)?;
        let first_magic = first.get(0..8) == Some(SUPER_MAGIC);
        let second_magic = second.get(0..8) == Some(SUPER_MAGIC);
        if !first_magic && !second_magic {
            return Ok(false);
        }
        if (first_magic && decode_superblock(&first, geometry.block_count).is_ok())
            || (second_magic && decode_superblock(&second, geometry.block_count).is_ok())
        {
            Ok(true)
        } else {
            Err(FsError::CorruptSuperblock)
        }
    }

    pub fn format(
        device: BlockDeviceObject,
        volume_object: EmuruHandle,
        uuid: [u8; 16],
        options: FormatOptions,
        crypto: VolumeCrypto,
    ) -> Result<Self, FsError> {
        let geometry = device.geometry();
        if volume_object.type_id() != TYPE_ID_VOLUME
            || geometry.logical_block_size < 4096
            || options.journal_blocks < 16
            || options.journal_blocks & 1 != 0
            || options.journal_blocks >= geometry.block_count.saturating_sub(10)
            || options.max_name_bytes == 0
            || options.max_name_bytes > 1024
            || options.encrypted != crypto.is_encrypted()
            || (options.encrypted && !crypto.is_unlocked())
        {
            return Err(FsError::InvalidFormat);
        }
        let data_start = 2u64
            .checked_add(options.journal_blocks)
            .ok_or(FsError::InvalidFormat)?;
        let allocator = ExtentAllocator::new(data_start, geometry.block_count - data_start)?;
        let media_generation = device.media_generation();
        let mut filesystem = Self {
            device,
            media_generation,
            volume_object,
            uuid,
            crypto,
            encrypted: options.encrypted,
            max_name_bytes: options.max_name_bytes,
            journal_blocks: options.journal_blocks,
            active_journal_bank: 0,
            log_tail: 0,
            checkpoint_count: 0,
            generation: 0,
            next_object_low: 2,
            read_only: false,
            nodes: BTreeMap::new(),
            directory: BTreeMap::new(),
            allocator,
            extent_references: BTreeMap::new(),
            verified: VerifiedCache::new(),
            verify_media: false,
        };
        let root = FsNode {
            id: ObjectId::ROOT,
            parent: None,
            name: Vec::new(),
            kind: ObjectKind::Directory,
            generation: 1,
            size: 0,
            extents: Vec::new(),
            integrity: Vec::new(),
        };
        let payload = encode_node(&root)?;
        filesystem.commit_record(1, &payload)?;
        filesystem.nodes.insert(root.id, root);
        // Populate both mirrors during format so either first-sector failure is
        // survivable before the second ordinary transaction.
        filesystem.write_superblock(0, filesystem.generation)?;
        filesystem.write_superblock(1, filesystem.generation)?;
        filesystem.device.flush(filesystem.media_generation)?;
        Ok(filesystem)
    }

    pub fn mount(
        mut device: BlockDeviceObject,
        volume_object: EmuruHandle,
        crypto: VolumeCrypto,
        max_name_bytes: u16,
    ) -> Result<Self, FsError> {
        if volume_object.type_id() != TYPE_ID_VOLUME || max_name_bytes == 0 || max_name_bytes > 1024
        {
            return Err(FsError::InvalidFormat);
        }
        let media_generation = device.media_generation();
        let block_size = device.geometry().logical_block_size as usize;
        let mut first = vec![0u8; block_size];
        let mut second = vec![0u8; block_size];
        device.read_blocks(media_generation, 0, &mut first)?;
        device.read_blocks(media_generation, 1, &mut second)?;
        let a = decode_superblock(&first, device.geometry().block_count).ok();
        let b = decode_superblock(&second, device.geometry().block_count).ok();
        let superblock = match (a, b) {
            (Some(a), Some(b)) => {
                if a.generation >= b.generation {
                    a
                } else {
                    b
                }
            }
            (Some(a), None) => a,
            (None, Some(b)) => b,
            (None, None) => return Err(FsError::CorruptSuperblock),
        };
        let encrypted = superblock.flags & FLAG_ENCRYPTED != 0;
        if encrypted != crypto.is_encrypted() || (encrypted && !crypto.is_unlocked()) {
            return Err(FsError::EncryptionMismatch);
        }
        if superblock.block_size != device.geometry().logical_block_size
            || superblock.block_count != device.geometry().block_count
            || superblock.active_journal_bank > 1
            || superblock.log_tail > superblock.journal_blocks / 2
            || superblock.max_name_bytes != max_name_bytes
        {
            return Err(FsError::CorruptSuperblock);
        }
        let data_start = 2 + superblock.journal_blocks;
        let allocator = ExtentAllocator::new(data_start, superblock.block_count - data_start)?;
        let mut filesystem = Self {
            device,
            media_generation,
            volume_object,
            uuid: superblock.uuid,
            crypto,
            encrypted,
            max_name_bytes,
            journal_blocks: superblock.journal_blocks,
            active_journal_bank: superblock.active_journal_bank,
            log_tail: superblock.log_tail,
            checkpoint_count: superblock.checkpoint_count,
            generation: superblock.generation,
            next_object_low: superblock.next_object_low,
            read_only: false,
            nodes: BTreeMap::new(),
            directory: BTreeMap::new(),
            allocator,
            extent_references: BTreeMap::new(),
            verified: VerifiedCache::new(),
            verify_media: false,
        };
        filesystem.replay_log()?;
        if !matches!(filesystem.nodes.get(&ObjectId::ROOT), Some(node) if node.kind == ObjectKind::Directory)
        {
            return Err(FsError::CorruptMetadata);
        }
        filesystem.rebuild_allocation_state()?;
        Ok(filesystem)
    }

    pub const fn root(&self) -> ObjectId {
        ObjectId::ROOT
    }

    pub const fn volume_uuid(&self) -> [u8; 16] {
        self.uuid
    }

    pub fn into_device(self) -> BlockDeviceObject {
        self.device
    }

    pub fn stats(&self) -> FsStats {
        FsStats {
            total_blocks: self.allocator.total_blocks(),
            free_blocks: self.allocator.free_blocks(),
            object_count: self.nodes.len() as u64,
            transaction: self.generation,
            log_blocks_used: self.log_tail,
            log_blocks_total: self.journal_bank_blocks(),
            active_journal_bank: self.active_journal_bank,
            checkpoints: self.checkpoint_count,
            fragmentation: self.allocator.fragmentation_score(),
        }
    }

    pub fn create(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        parent: ObjectId,
        name: &[u8],
        kind: ObjectKind,
    ) -> Result<ObjectId, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_CREATE))?;
        self.ensure_writable()?;
        self.validate_name(name)?;
        if !matches!(self.nodes.get(&parent), Some(node) if node.kind == ObjectKind::Directory) {
            return Err(FsError::NotDirectory);
        }
        if self.directory.contains_key(&(parent, name.to_vec())) {
            return Err(FsError::AlreadyExists);
        }
        let low = self.next_object_low;
        self.next_object_low = self
            .next_object_low
            .checked_add(1)
            .ok_or(FsError::ObjectIdExhausted)?;
        let id = ObjectId {
            high: u64::from_le_bytes(self.uuid[0..8].try_into().unwrap()),
            low,
        };
        let node = FsNode {
            id,
            parent: Some(parent),
            name: name.to_vec(),
            kind,
            generation: 1,
            size: 0,
            extents: Vec::new(),
            integrity: Vec::new(),
        };
        let payload = encode_node(&node)?;
        if let Err(error) = self.commit_record(1, &payload) {
            self.next_object_low = low;
            return Err(error);
        }
        self.directory.insert((parent, node.name.clone()), id);
        self.nodes.insert(id, node);
        Ok(id)
    }

    /// Creates independent objects with one capability check and one durable
    /// metadata publication. `transaction_byte_limit` is an explicit caller
    /// budget; the filesystem never grows an unbounded transaction implicitly.
    pub fn create_many(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        requests: &[CreateSpec<'_>],
        transaction_byte_limit: usize,
    ) -> Result<Vec<ObjectId>, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_CREATE))?;
        self.ensure_writable()?;
        if requests.is_empty() {
            return Err(FsError::EmptyTransaction);
        }
        if transaction_byte_limit == 0 {
            return Err(FsError::TransactionLimit);
        }
        let first_id = self.next_object_low;
        let final_id = first_id
            .checked_add(requests.len() as u64)
            .ok_or(FsError::ObjectIdExhausted)?;
        let high = u64::from_le_bytes(self.uuid[0..8].try_into().unwrap());
        let mut names = BTreeSet::new();
        let mut nodes = Vec::new();
        let mut ids = Vec::new();
        nodes
            .try_reserve_exact(requests.len())
            .map_err(|_| FsError::TransactionLimit)?;
        ids.try_reserve_exact(requests.len())
            .map_err(|_| FsError::TransactionLimit)?;
        for (index, request) in requests.iter().enumerate() {
            self.validate_name(request.name)?;
            if !matches!(self.nodes.get(&request.parent), Some(node) if node.kind == ObjectKind::Directory)
            {
                return Err(FsError::NotDirectory);
            }
            let key = (request.parent, request.name.to_vec());
            if self.directory.contains_key(&key) || !names.insert(key) {
                return Err(FsError::AlreadyExists);
            }
            let id = ObjectId {
                high,
                low: first_id + index as u64,
            };
            ids.push(id);
            nodes.push(FsNode {
                id,
                parent: Some(request.parent),
                name: request.name.to_vec(),
                kind: request.kind,
                generation: 1,
                size: 0,
                extents: Vec::new(),
                integrity: Vec::new(),
            });
        }
        let payload = encode_node_sequence(&nodes)?;
        if payload.len() > transaction_byte_limit {
            return Err(FsError::TransactionLimit);
        }
        self.next_object_low = final_id;
        if let Err(error) = self.commit_record(4, &payload) {
            self.next_object_low = first_id;
            return Err(error);
        }
        for node in nodes {
            self.directory
                .insert((node.parent.unwrap(), node.name.clone()), node.id);
            self.nodes.insert(node.id, node);
        }
        Ok(ids)
    }

    pub fn lookup(
        &self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        parent: ObjectId,
        name: &[u8],
    ) -> Result<ObjectId, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_READ))?;
        self.directory
            .get(&(parent, name.to_vec()))
            .copied()
            .ok_or(FsError::NotFound)
    }

    pub fn list(
        &self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        directory: ObjectId,
    ) -> Result<Vec<DirectoryEntry>, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_READ))?;
        if !matches!(self.nodes.get(&directory), Some(node) if node.kind == ObjectKind::Directory) {
            return Err(FsError::NotDirectory);
        }
        Ok(self
            .directory
            .range((directory, Vec::new())..)
            .take_while(|((parent, _), _)| *parent == directory)
            .filter_map(|(_, id)| self.nodes.get(id))
            .map(|node| DirectoryEntry {
                id: node.id,
                kind: node.kind,
                name: node.name.clone(),
                size: node.size,
                generation: node.generation,
            })
            .collect())
    }

    /// Renames or reparents an object without moving file data.
    pub fn move_object(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
        new_parent: ObjectId,
        new_name: &[u8],
    ) -> Result<(), FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_MOVE))?;
        self.ensure_writable()?;
        self.validate_name(new_name)?;
        if id == ObjectId::ROOT {
            return Err(FsError::Denied(AccessDenial::MissingRights));
        }
        if !matches!(self.nodes.get(&new_parent), Some(node) if node.kind == ObjectKind::Directory)
        {
            return Err(FsError::NotDirectory);
        }
        // Directories form a strict tree. Walk only parent links, so cycle
        // prevention is O(depth) and allocates nothing.
        let mut ancestor = Some(new_parent);
        while let Some(candidate) = ancestor {
            if candidate == id {
                return Err(FsError::InvalidMove);
            }
            ancestor = self.nodes.get(&candidate).and_then(|node| node.parent);
        }
        if self
            .directory
            .contains_key(&(new_parent, new_name.to_vec()))
        {
            return Err(FsError::AlreadyExists);
        }
        let mut replacement = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
        let old_parent = replacement.parent.ok_or(FsError::CorruptMetadata)?;
        let old_name = replacement.name.clone();
        replacement.parent = Some(new_parent);
        replacement.name = new_name.to_vec();
        replacement.generation = replacement.generation.wrapping_add(1).max(1);
        self.commit_record(1, &encode_node(&replacement)?)?;
        self.directory.remove(&(old_parent, old_name));
        self.directory
            .insert((new_parent, replacement.name.clone()), id);
        self.nodes.insert(id, replacement);
        Ok(())
    }

    pub fn write_file(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
        bytes: &[u8],
    ) -> Result<(), FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_WRITE))?;
        self.ensure_writable()?;
        self.rewrite_file(id, bytes)
    }

    pub fn read_file(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
    ) -> Result<Vec<u8>, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_READ))?;
        self.read_file_unchecked(id)
    }

    /// Reads only the encrypted blocks intersecting the requested byte range.
    /// This is the normal file-handle path; callers no longer materialize an
    /// entire multi-gigabyte object to satisfy a small `read_at` request.
    pub fn read_file_range(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
        offset: u64,
        output: &mut [u8],
    ) -> Result<usize, FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_READ))?;
        let node = self.nodes.get(&id).ok_or(FsError::NotFound)?;
        if node.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        if output.is_empty() || offset >= node.size {
            return Ok(0);
        }
        let available = node.size - offset;
        let count = core::cmp::min(output.len() as u64, available) as usize;
        let block_size = self.device.geometry().logical_block_size as usize;
        let first_block =
            usize::try_from(offset / block_size as u64).map_err(|_| FsError::FileTooLarge)?;
        let last_byte = offset
            .checked_add(count as u64 - 1)
            .ok_or(FsError::FileTooLarge)?;
        let last_block =
            usize::try_from(last_byte / block_size as u64).map_err(|_| FsError::FileTooLarge)?;
        let entries = node
            .integrity
            .get(first_block..=last_block)
            .ok_or(FsError::CorruptMetadata)?
            .to_vec();
        let entries = entries.as_slice();
        let mut plaintext = vec![0u8; entries.len() * block_size];
        self.open_blocks(entries, &mut plaintext)?;
        let skip = (offset - first_block as u64 * block_size as u64) as usize;
        output[..count].copy_from_slice(&plaintext[skip..skip + count]);
        Ok(count)
    }

    /// O(number of extents) reflink. Data blocks become copy-on-write shared;
    /// no file payload is copied.
    pub fn clone_file(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        source: ObjectId,
        parent: ObjectId,
        name: &[u8],
    ) -> Result<ObjectId, FsError> {
        self.authorize(
            capabilities,
            access,
            Rights::from_bits(RIGHT_FS_READ | RIGHT_FS_CREATE),
        )?;
        self.ensure_writable()?;
        self.validate_name(name)?;
        let source_node = self.nodes.get(&source).cloned().ok_or(FsError::NotFound)?;
        if source_node.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        if !matches!(self.nodes.get(&parent), Some(node) if node.kind == ObjectKind::Directory) {
            return Err(FsError::NotDirectory);
        }
        if self.directory.contains_key(&(parent, name.to_vec())) {
            return Err(FsError::AlreadyExists);
        }
        let low = self.next_object_low;
        self.next_object_low = low.checked_add(1).ok_or(FsError::ObjectIdExhausted)?;
        let mut clone = source_node;
        clone.id = ObjectId {
            high: u64::from_le_bytes(self.uuid[0..8].try_into().unwrap()),
            low,
        };
        clone.parent = Some(parent);
        clone.name = name.to_vec();
        clone.generation = 1;
        if let Err(error) = self.commit_record(1, &encode_node(&clone)?) {
            self.next_object_low = low;
            return Err(error);
        }
        self.reference_extents(&clone.extents);
        self.directory
            .insert((parent, clone.name.clone()), clone.id);
        let id = clone.id;
        self.nodes.insert(id, clone);
        Ok(id)
    }

    pub fn delete(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
    ) -> Result<(), FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_DELETE))?;
        self.ensure_writable()?;
        if id == ObjectId::ROOT {
            return Err(FsError::Denied(AccessDenial::MissingRights));
        }
        let node = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
        if node.kind == ObjectKind::Directory
            && self.directory.keys().any(|(parent, _)| *parent == id)
        {
            return Err(FsError::DirectoryNotEmpty);
        }
        let mut payload = Vec::with_capacity(16);
        push_object_id(&mut payload, id);
        self.commit_record(2, &payload)?;
        if let Some(parent) = node.parent {
            self.directory.remove(&(parent, node.name.clone()));
        }
        self.nodes.remove(&id);
        self.unreference_extents(&node.extents)?;
        Ok(())
    }

    /// Full consistency pass (fsck): every reachable file's blocks are read,
    /// decrypted and checked against their CRC32C; nodes whose parent is
    /// missing are reported as orphans. Read-only.
    pub fn check(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
    ) -> Result<FsCheck, FsError> {
        self.authorize(
            capabilities,
            access,
            Rights::from_bits(RIGHT_FS_READ | RIGHT_FS_ADMIN),
        )?;
        // The point is to read the medium, not our memory of it.
        self.verify_media = true;
        let report = self.check_objects();
        self.verify_media = false;
        report
    }

    fn check_objects(&mut self) -> Result<FsCheck, FsError> {
        let mut report = FsCheck::default();
        let ids: Vec<ObjectId> = self.nodes.keys().copied().collect();
        for id in ids {
            let node = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
            report.objects += 1;
            if let Some(parent) = node.parent {
                if !self.nodes.contains_key(&parent) {
                    report.orphans.push(id);
                }
            }
            match node.kind {
                ObjectKind::Directory => report.directories += 1,
                ObjectKind::File => {
                    report.files += 1;
                    report.extents += node.extents.len() as u64;
                    if node.extents.len() > 1 {
                        report.fragmented += 1;
                    }
                    report.blocks += node.integrity.len() as u64;
                    if self.read_file_unchecked(id).is_err() {
                        report.corrupt.push(id);
                    }
                }
            }
        }
        Ok(report)
    }

    /// Files stored in more than one extent, for the defragmenter.
    pub fn fragmented_files(&self) -> Vec<ObjectId> {
        self.nodes
            .values()
            .filter(|n| n.kind == ObjectKind::File && n.extents.len() > 1)
            .map(|n| n.id)
            .collect()
    }

    /// "/a/b" for an object, walking parents (diagnostics only).
    pub fn path_of(&self, mut id: ObjectId) -> Vec<u8> {
        let mut parts: Vec<Vec<u8>> = Vec::new();
        for _ in 0..64 {
            let Some(node) = self.nodes.get(&id) else {
                break;
            };
            let Some(parent) = node.parent else { break };
            parts.push(node.name.clone());
            id = parent;
        }
        let mut out = Vec::new();
        for part in parts.iter().rev() {
            out.push(b'/');
            out.extend_from_slice(part);
        }
        if out.is_empty() {
            out.push(b'/');
        }
        out
    }

    /// Rewrites a fragmented file into one contiguous extent where space
    /// permits. The old mapping remains valid until the new mapping commits.
    pub fn defragment_file(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
    ) -> Result<bool, FsError> {
        self.authorize(
            capabilities,
            access,
            Rights::from_bits(RIGHT_FS_READ | RIGHT_FS_WRITE | RIGHT_FS_DEFRAGMENT),
        )?;
        self.ensure_writable()?;
        let node = self.nodes.get(&id).ok_or(FsError::NotFound)?;
        if node.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        if node.extents.len() <= 1 {
            return Ok(false);
        }
        let data = self.read_file_unchecked(id)?;
        self.rewrite_file_contiguous(id, &data)?;
        Ok(true)
    }

    fn rewrite_file(&mut self, id: ObjectId, bytes: &[u8]) -> Result<(), FsError> {
        self.rewrite_file_with_limit(id, bytes, u64::MAX, true)
    }

    fn rewrite_file_contiguous(&mut self, id: ObjectId, bytes: &[u8]) -> Result<(), FsError> {
        let block_size = self.device.geometry().logical_block_size as u64;
        let blocks = if bytes.is_empty() {
            0
        } else {
            ((bytes.len() as u64 - 1) / block_size) + 1
        };
        self.rewrite_file_with_limit(id, bytes, blocks.max(1), false)
    }

    fn rewrite_file_with_limit(
        &mut self,
        id: ObjectId,
        bytes: &[u8],
        maximum_extent_blocks: u64,
        allow_fragmentation: bool,
    ) -> Result<(), FsError> {
        let old = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
        if old.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        let block_size = self.device.geometry().logical_block_size as usize;
        let block_count = if bytes.is_empty() {
            0
        } else {
            bytes
                .len()
                .checked_add(block_size - 1)
                .ok_or(FsError::FileTooLarge)?
                / block_size
        };
        let block_count_u64 = u64::try_from(block_count).map_err(|_| FsError::FileTooLarge)?;
        let new_extents =
            self.allocate_extents(block_count_u64, maximum_extent_blocks, allow_fragmentation)?;
        let transaction = self
            .generation
            .checked_add(1)
            .ok_or(FsError::ObjectIdExhausted)?;
        let write_result = self.write_new_data(&new_extents, transaction, bytes);
        let integrity = match write_result {
            Ok(integrity) => integrity,
            Err(error) => {
                self.release_unreferenced(&new_extents);
                return Err(error);
            }
        };
        if let Err(error) = self.device.flush(self.media_generation) {
            self.release_unreferenced(&new_extents);
            return Err(error.into());
        }
        let mut replacement = old.clone();
        replacement.generation = replacement.generation.wrapping_add(1).max(1);
        replacement.size = bytes.len() as u64;
        replacement.extents = new_extents.clone();
        replacement.integrity = integrity;
        if let Err(error) = self.commit_record(1, &encode_node(&replacement)?) {
            self.release_unreferenced(&new_extents);
            return Err(error);
        }
        self.reference_extents(&new_extents);
        self.nodes.insert(id, replacement);
        self.unreference_extents(&old.extents)?;
        Ok(())
    }

    /// Writes `input` at `offset`, re-encrypting only the blocks it touches.
    /// Untouched blocks keep their physical location; replaced blocks are cut
    /// out of their extents and freed, so a file's extents still cover exactly
    /// its blocks. Appending N bytes costs O(N) data work instead of
    /// O(file size). Extents shared with a reflink clone are not split: that
    /// rare case falls back to rewriting the whole file.
    pub fn write_file_range(
        &mut self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        id: ObjectId,
        offset: u64,
        input: &[u8],
    ) -> Result<(), FsError> {
        self.authorize(capabilities, access, Rights::from_bits(RIGHT_FS_WRITE))?;
        self.ensure_writable()?;
        if input.is_empty() {
            return Ok(());
        }
        let old = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
        if old.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        let block_size = self.device.geometry().logical_block_size as u64;
        let end = offset
            .checked_add(input.len() as u64)
            .ok_or(FsError::FileTooLarge)?;
        let old_blocks = old.integrity.len() as u64;
        let first = offset / block_size;
        let last = (end - 1) / block_size;
        // A write past the end zero-fills the gap blocks too.
        let start = first.min(old_blocks);
        let count = last - start + 1;

        // Logical blocks [start, replaced_end) already exist and are replaced.
        // Extents list a file's blocks in logical order, so each extent
        // covers a known logical span.
        let replaced_end = (last + 1).min(old_blocks);
        let mut shared = false;
        let mut span = 0u64;
        for extent in &old.extents {
            let (l0, l1) = (span, span + extent.blocks);
            span = l1;
            if start.max(l0) < replaced_end.min(l1)
                && self.extent_references.get(extent).copied().unwrap_or(0) > 1
            {
                shared = true;
            }
        }
        if shared {
            let mut bytes = self.read_file_unchecked(id)?;
            let end_usize = usize::try_from(end).map_err(|_| FsError::FileTooLarge)?;
            if bytes.len() < end_usize {
                bytes.resize(end_usize, 0);
            }
            bytes[offset as usize..end_usize].copy_from_slice(input);
            return self.rewrite_file(id, &bytes);
        }

        // Only the first and last blocks can be partly overwritten existing
        // data (blocks in a gap past the end are new zeros): read those two.
        let bs = block_size as usize;
        let mut head: Option<Vec<u8>> = None;
        let mut tail: Option<Vec<u8>> = None;
        for (logical, slot) in [(first, &mut head), (last, &mut tail)] {
            let block_start = logical * block_size;
            let covered = offset <= block_start && end >= block_start + block_size;
            if logical < old_blocks && !covered && slot.is_none() {
                let mut ciphertext = vec![0u8; bs];
                let mut plaintext = vec![0u8; bs];
                let integrity = old.integrity[logical as usize];
                self.open_block_into(&integrity, &mut ciphertext, &mut plaintext)?;
                *slot = Some(plaintext);
            }
        }
        if first == last && tail.is_none() {
            tail = head.clone();
        }

        let new_extents = self.allocate_extents(count, u64::MAX, true)?;
        let transaction = self
            .generation
            .checked_add(1)
            .ok_or(FsError::ObjectIdExhausted)?;
        let sealed = self.seal_extents(&new_extents, transaction, |index, block| {
            let logical = start + index as u64;
            if logical == first {
                if let Some(old_block) = &head {
                    block.copy_from_slice(old_block);
                }
            } else if logical == last {
                if let Some(old_block) = &tail {
                    block.copy_from_slice(old_block);
                }
            }
            let block_start = logical * block_size;
            let from = offset.max(block_start);
            let to = end.min(block_start + block_size);
            if from < to {
                block[(from - block_start) as usize..(to - block_start) as usize]
                    .copy_from_slice(&input[(from - offset) as usize..(to - offset) as usize]);
            }
        });
        let written = match sealed.and_then(|w| {
            self.device
                .flush(self.media_generation)
                .map(|_| w)
                .map_err(Into::into)
        }) {
            Ok(written) => written,
            Err(error) => {
                self.release_unreferenced(&new_extents);
                return Err(error);
            }
        };

        // Cut the replaced span out of the extents that held it, keeping
        // logical order: pieces before the write, the new blocks, pieces after.
        let mut before = Vec::with_capacity(old.extents.len());
        let mut after = Vec::new();
        let mut split: Vec<(Extent, Vec<Extent>, Extent)> = Vec::new();
        let mut span = 0u64;
        for extent in &old.extents {
            let (l0, l1) = (span, span + extent.blocks);
            span = l1;
            let (cut0, cut1) = (start.max(l0), replaced_end.min(l1));
            if cut0 >= cut1 {
                if l1 <= start {
                    before.push(*extent)
                } else {
                    after.push(*extent)
                }
                continue;
            }
            let mut pieces = Vec::new();
            if cut0 > l0 {
                let piece = Extent {
                    start: extent.start,
                    blocks: cut0 - l0,
                };
                before.push(piece);
                pieces.push(piece);
            }
            if cut1 < l1 {
                let piece = Extent {
                    start: extent.start + (cut1 - l0),
                    blocks: l1 - cut1,
                };
                after.push(piece);
                pieces.push(piece);
            }
            let hole = Extent {
                start: extent.start + (cut0 - l0),
                blocks: cut1 - cut0,
            };
            split.push((*extent, pieces, hole));
        }
        let mut kept = before;
        kept.extend_from_slice(&new_extents);
        kept.extend_from_slice(&after);

        let mut replacement = old.clone();
        replacement.generation = replacement.generation.wrapping_add(1).max(1);
        replacement.size = old.size.max(end);
        let replaced_count = (replaced_end - start) as usize;
        replacement
            .integrity
            .splice(start as usize..start as usize + replaced_count, written);
        replacement.extents = kept;
        let encoded = match encode_node(&replacement) {
            Ok(encoded) => encoded,
            Err(error) => {
                self.release_unreferenced(&new_extents);
                return Err(error);
            }
        };
        if let Err(error) = self.commit_record(1, &encoded) {
            self.release_unreferenced(&new_extents);
            return Err(error);
        }
        self.reference_extents(&new_extents);
        for (whole, pieces, hole) in split {
            self.extent_references.remove(&whole);
            self.reference_extents(&pieces);
            self.allocator.release(hole)?;
            if self.device.geometry().supports_discard {
                let _ = self
                    .device
                    .discard(self.media_generation, hole.start, hole.blocks);
            }
        }
        self.nodes.insert(id, replacement);
        Ok(())
    }

    fn open_block_into(
        &mut self,
        integrity: &BlockIntegrity,
        ciphertext: &mut [u8],
        plaintext: &mut [u8],
    ) -> Result<(), FsError> {
        self.device
            .read_blocks(self.media_generation, integrity.physical_block, ciphertext)?;
        self.crypto.open_block(
            &self.uuid,
            integrity.physical_block,
            integrity.transaction,
            ciphertext,
            &integrity.tag,
            plaintext,
        )?;
        if crc32c(plaintext) != integrity.checksum {
            return Err(FsError::CorruptMetadata);
        }
        Ok(())
    }

    fn read_file_unchecked(&mut self, id: ObjectId) -> Result<Vec<u8>, FsError> {
        let node = self.nodes.get(&id).cloned().ok_or(FsError::NotFound)?;
        if node.kind != ObjectKind::File {
            return Err(FsError::NotFile);
        }
        let block_size = self.device.geometry().logical_block_size as usize;
        let capacity = node
            .integrity
            .len()
            .checked_mul(block_size)
            .ok_or(FsError::FileTooLarge)?;
        let mut output = vec![0u8; capacity];
        self.open_blocks(&node.integrity, &mut output)?;
        output.truncate(usize::try_from(node.size).map_err(|_| FsError::FileTooLarge)?);
        Ok(output)
    }

    fn write_new_data(
        &mut self,
        extents: &[Extent],
        transaction: u64,
        bytes: &[u8],
    ) -> Result<Vec<BlockIntegrity>, FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        self.seal_extents(extents, transaction, |index, block| {
            let from = index * block_size;
            if from < bytes.len() {
                let copy = core::cmp::min(bytes.len() - from, block_size);
                block[..copy].copy_from_slice(&bytes[from..from + copy]);
            }
        })
    }

    /// Seals blocks into `extents` in order and writes each contiguous run
    /// with one device command (up to max_transfer_blocks), instead of one
    /// command per block. `fill(i, block)` writes the i-th block's plaintext
    /// into a zeroed buffer.
    fn seal_extents(
        &mut self,
        extents: &[Extent],
        transaction: u64,
        mut fill: impl FnMut(usize, &mut [u8]),
    ) -> Result<Vec<BlockIntegrity>, FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let max_blocks = (self.device.geometry().max_transfer_blocks as usize).max(1);
        let total: u64 = extents.iter().map(|extent| extent.blocks).sum();
        let batch_blocks = core::cmp::min(total as usize, max_blocks).max(1);
        let mut plaintext = vec![0u8; block_size];
        let mut batch = vec![0u8; batch_blocks * block_size];
        let mut integrity = Vec::with_capacity(total as usize);
        let mut index = 0usize;
        for extent in extents {
            let mut physical = extent.start;
            let end = extent.start + extent.blocks;
            while physical < end {
                let run = core::cmp::min((end - physical) as usize, batch_blocks);
                for k in 0..run {
                    plaintext.fill(0);
                    fill(index, &mut plaintext);
                    let physical_block = physical + k as u64;
                    let checksum = crc32c(&plaintext);
                    let tag = self.crypto.seal_block(
                        &self.uuid,
                        physical_block,
                        transaction,
                        &plaintext,
                        &mut batch[k * block_size..(k + 1) * block_size],
                    )?;
                    integrity.push(BlockIntegrity {
                        physical_block,
                        transaction,
                        checksum,
                        tag,
                    });
                    index += 1;
                }
                self.write_chunks(physical, &batch[..run * block_size])?;
                physical += run as u64;
            }
        }
        Ok(integrity)
    }

    /// Reads and verifies `integrity` blocks into `output` (one block size
    /// each), one device command per physically contiguous run.
    fn open_blocks(
        &mut self,
        integrity: &[BlockIntegrity],
        output: &mut [u8],
    ) -> Result<(), FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        if !self.verify_media && self.verified.copy_run(integrity, block_size, output) {
            return Ok(());
        }
        let max_blocks = (self.device.geometry().max_transfer_blocks as usize).max(1);
        let batch_blocks = core::cmp::min(integrity.len(), max_blocks).max(1);
        let mut batch = vec![0u8; batch_blocks * block_size];
        let mut i = 0usize;
        while i < integrity.len() {
            let first = integrity[i].physical_block;
            let mut run = 1usize;
            while i + run < integrity.len()
                && run < batch_blocks
                && integrity[i + run].physical_block == first + run as u64
            {
                run += 1;
            }
            self.read_chunks(first, &mut batch[..run * block_size])?;
            for k in 0..run {
                let entry = &integrity[i + k];
                let destination = &mut output[(i + k) * block_size..(i + k + 1) * block_size];
                self.crypto.open_block(
                    &self.uuid,
                    entry.physical_block,
                    entry.transaction,
                    &batch[k * block_size..(k + 1) * block_size],
                    &entry.tag,
                    destination,
                )?;
                if crc32c(destination) != entry.checksum {
                    return Err(FsError::CorruptMetadata);
                }
                self.verified.insert(entry, destination);
            }
            i += run;
        }
        Ok(())
    }

    fn allocate_extents(
        &mut self,
        mut blocks: u64,
        maximum_extent_blocks: u64,
        allow_fragmentation: bool,
    ) -> Result<Vec<Extent>, FsError> {
        if blocks == 0 {
            return Ok(Vec::new());
        }
        if blocks > self.allocator.free_blocks() {
            return Err(FsError::Extent(ExtentError::OutOfSpace));
        }
        let mut output = Vec::new();
        while blocks != 0 {
            let mut attempt = core::cmp::min(blocks, maximum_extent_blocks.max(1));
            loop {
                match self.allocator.allocate(attempt, 1) {
                    Ok(extent) => {
                        output.push(extent);
                        blocks -= attempt;
                        break;
                    }
                    Err(ExtentError::OutOfSpace) if allow_fragmentation && attempt > 1 => {
                        attempt = (attempt / 2).max(1);
                    }
                    Err(error) => {
                        self.release_unreferenced(&output);
                        return Err(error.into());
                    }
                }
            }
        }
        Ok(output)
    }

    fn authorize(
        &self,
        capabilities: &CapabilitySpace<'_>,
        access: FsAccess,
        required_rights: Rights,
    ) -> Result<(), FsError> {
        let grant = capabilities
            .authorize(AccessRequest {
                token: access.token,
                subject: access.subject,
                required_rights,
                expected_object_type: TYPE_ID_VOLUME,
                context: access.context,
            })
            .map_err(FsError::Denied)?;
        if grant.object != self.volume_object {
            return Err(FsError::WrongAuthorityObject);
        }
        Ok(())
    }

    fn ensure_writable(&self) -> Result<(), FsError> {
        if self.read_only {
            Err(FsError::ReadOnly)
        } else {
            Ok(())
        }
    }

    fn validate_name(&self, name: &[u8]) -> Result<(), FsError> {
        if name.is_empty()
            || name.len() > self.max_name_bytes as usize
            || name.iter().any(|byte| *byte == 0 || *byte == b'/')
        {
            Err(FsError::InvalidName)
        } else {
            Ok(())
        }
    }

    fn reference_extents(&mut self, extents: &[Extent]) {
        for extent in extents {
            *self.extent_references.entry(*extent).or_insert(0) += 1;
        }
    }

    fn unreference_extents(&mut self, extents: &[Extent]) -> Result<(), FsError> {
        for extent in extents {
            let count = self
                .extent_references
                .get_mut(extent)
                .ok_or(FsError::CorruptMetadata)?;
            *count -= 1;
            if *count == 0 {
                self.extent_references.remove(extent);
                self.allocator.release(*extent)?;
                if self.device.geometry().supports_discard {
                    let _ = self
                        .device
                        .discard(self.media_generation, extent.start, extent.blocks);
                }
            }
        }
        Ok(())
    }

    fn release_unreferenced(&mut self, extents: &[Extent]) {
        for extent in extents {
            let _ = self.allocator.release(*extent);
        }
    }

    #[inline]
    const fn journal_bank_blocks(&self) -> u64 {
        self.journal_blocks / 2
    }

    #[inline]
    const fn journal_bank_start(&self, bank: u8) -> u64 {
        2 + bank as u64 * self.journal_bank_blocks()
    }

    fn record_block_count(&self, payload_len: usize) -> Result<u64, FsError> {
        if payload_len > u32::MAX as usize {
            return Err(FsError::FileTooLarge);
        }
        let block_size = self.device.geometry().logical_block_size as usize;
        let bytes = RECORD_HEADER_BYTES
            .checked_add(payload_len)
            .and_then(|value| value.checked_add(block_size - 1))
            .ok_or(FsError::FileTooLarge)?;
        Ok((bytes / block_size) as u64)
    }

    fn encode_record(
        &self,
        operation: u8,
        transaction: u64,
        payload: &[u8],
    ) -> Result<Vec<u8>, FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let blocks = self.record_block_count(payload.len())? as usize;
        let mut record = vec![0u8; blocks * block_size];
        record[0..8].copy_from_slice(RECORD_MAGIC);
        record[8..10].copy_from_slice(&(FORMAT_VERSION as u16).to_le_bytes());
        record[10] = operation;
        record[16..24].copy_from_slice(&transaction.to_le_bytes());
        record[24..28].copy_from_slice(&(payload.len() as u32).to_le_bytes());
        record[28..32].copy_from_slice(&crc32c(payload).to_le_bytes());
        record[RECORD_HEADER_BYTES..RECORD_HEADER_BYTES + payload.len()].copy_from_slice(payload);
        Ok(record)
    }

    fn commit_record(&mut self, operation: u8, payload: &[u8]) -> Result<u64, FsError> {
        self.ensure_writable()?;
        let record_blocks = self.record_block_count(payload.len())?;
        if record_blocks > self.journal_bank_blocks() {
            return Err(FsError::JournalFull);
        }
        if self.log_tail.saturating_add(record_blocks) > self.journal_bank_blocks() {
            self.checkpoint_live_state(record_blocks)?;
        }
        let transaction = self
            .generation
            .checked_add(1)
            .ok_or(FsError::ObjectIdExhausted)?;
        let record = self.encode_record(operation, transaction, payload)?;
        let record_lba = self.journal_bank_start(self.active_journal_bank) + self.log_tail;
        self.write_chunks(record_lba, &record)?;
        self.device.flush(self.media_generation)?;

        let new_tail = self.log_tail + record_blocks;
        self.publish_superblock(
            transaction,
            new_tail,
            self.active_journal_bank,
            self.checkpoint_count,
        )?;
        self.log_tail = new_tail;
        self.generation = transaction;
        Ok(transaction)
    }

    /// Writes a complete live-object snapshot to the inactive bank, flushes it,
    /// and only then switches the mirrored superblock. The previously active
    /// bank remains a valid recovery source until the switch is durable.
    fn checkpoint_live_state(&mut self, required_after_checkpoint: u64) -> Result<(), FsError> {
        let payload = encode_checkpoint(&self.nodes)?;
        let checkpoint_blocks = self.record_block_count(payload.len())?;
        if checkpoint_blocks.saturating_add(required_after_checkpoint) > self.journal_bank_blocks()
        {
            return Err(FsError::JournalFull);
        }
        let transaction = self
            .generation
            .checked_add(1)
            .ok_or(FsError::ObjectIdExhausted)?;
        let target_bank = self.active_journal_bank ^ 1;
        let record = self.encode_record(3, transaction, &payload)?;
        self.write_chunks(self.journal_bank_start(target_bank), &record)?;
        self.device.flush(self.media_generation)?;

        let checkpoint_count = self.checkpoint_count.saturating_add(1);
        self.publish_superblock(
            transaction,
            checkpoint_blocks,
            target_bank,
            checkpoint_count,
        )?;
        self.active_journal_bank = target_bank;
        self.log_tail = checkpoint_blocks;
        self.generation = transaction;
        self.checkpoint_count = checkpoint_count;
        Ok(())
    }

    fn publish_superblock(
        &mut self,
        generation: u64,
        log_tail: u64,
        active_bank: u8,
        checkpoint_count: u64,
    ) -> Result<(), FsError> {
        let superblock =
            self.encode_superblock(generation, log_tail, active_bank, checkpoint_count)?;
        let slot = generation & 1;
        if self
            .device
            .write_blocks(self.media_generation, slot, &superblock)
            .is_err()
            || self.device.flush(self.media_generation).is_err()
        {
            // Once a superblock write begins, the caller cannot know whether
            // recovery will observe it. Freeze mutation rather than guessing.
            self.read_only = true;
            return Err(FsError::CommitUncertain);
        }
        Ok(())
    }

    fn write_chunks(&mut self, mut lba: u64, mut bytes: &[u8]) -> Result<(), FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let max_bytes = self.device.geometry().max_transfer_blocks as usize * block_size;
        while !bytes.is_empty() {
            let length = core::cmp::min(bytes.len(), max_bytes);
            self.device
                .write_blocks(self.media_generation, lba, &bytes[..length])?;
            lba += (length / block_size) as u64;
            bytes = &bytes[length..];
        }
        Ok(())
    }

    fn read_chunks(&mut self, mut lba: u64, mut bytes: &mut [u8]) -> Result<(), FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let max_bytes = self.device.geometry().max_transfer_blocks as usize * block_size;
        while !bytes.is_empty() {
            let length = core::cmp::min(bytes.len(), max_bytes);
            let (current, rest) = bytes.split_at_mut(length);
            self.device
                .read_blocks(self.media_generation, lba, current)?;
            lba += (length / block_size) as u64;
            bytes = rest;
        }
        Ok(())
    }

    fn encode_superblock(
        &self,
        generation: u64,
        log_tail: u64,
        active_bank: u8,
        checkpoint_count: u64,
    ) -> Result<Vec<u8>, FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let mut block = vec![0u8; block_size];
        block[0..8].copy_from_slice(SUPER_MAGIC);
        block[8..12].copy_from_slice(&FORMAT_VERSION.to_le_bytes());
        block[16..20].copy_from_slice(&self.device.geometry().logical_block_size.to_le_bytes());
        let flags = if self.encrypted { FLAG_ENCRYPTED } else { 0 };
        block[20..24].copy_from_slice(&flags.to_le_bytes());
        block[24..40].copy_from_slice(&self.uuid);
        block[40..48].copy_from_slice(&generation.to_le_bytes());
        block[48..56].copy_from_slice(&self.device.geometry().block_count.to_le_bytes());
        block[56..64].copy_from_slice(&self.journal_blocks.to_le_bytes());
        block[64..72].copy_from_slice(&log_tail.to_le_bytes());
        block[72..80].copy_from_slice(&self.next_object_low.to_le_bytes());
        block[80] = active_bank;
        block[82..84].copy_from_slice(&self.max_name_bytes.to_le_bytes());
        block[88..96].copy_from_slice(&checkpoint_count.to_le_bytes());
        let checksum = crc32c(&block);
        block[SUPER_CRC_OFFSET..SUPER_CRC_OFFSET + 4].copy_from_slice(&checksum.to_le_bytes());
        Ok(block)
    }

    fn write_superblock(&mut self, slot: u64, generation: u64) -> Result<(), FsError> {
        let block = self.encode_superblock(
            generation,
            self.log_tail,
            self.active_journal_bank,
            self.checkpoint_count,
        )?;
        self.device
            .write_blocks(self.media_generation, slot, &block)?;
        Ok(())
    }

    fn replay_log(&mut self) -> Result<(), FsError> {
        let block_size = self.device.geometry().logical_block_size as usize;
        let mut cursor = 0u64;
        let mut previous_transaction = 0u64;
        while cursor < self.log_tail {
            let mut first = vec![0u8; block_size];
            let bank_start = self.journal_bank_start(self.active_journal_bank);
            self.device
                .read_blocks(self.media_generation, bank_start + cursor, &mut first)?;
            if &first[0..8] != RECORD_MAGIC
                || u16::from_le_bytes(first[8..10].try_into().unwrap()) as u32 != FORMAT_VERSION
            {
                return Err(FsError::CorruptMetadata);
            }
            let operation = first[10];
            let transaction = u64::from_le_bytes(first[16..24].try_into().unwrap());
            let payload_len = u32::from_le_bytes(first[24..28].try_into().unwrap()) as usize;
            let payload_crc = u32::from_le_bytes(first[28..32].try_into().unwrap());
            let total = RECORD_HEADER_BYTES
                .checked_add(payload_len)
                .ok_or(FsError::CorruptMetadata)?;
            let blocks = total
                .checked_add(block_size - 1)
                .ok_or(FsError::CorruptMetadata)?
                / block_size;
            if cursor + blocks as u64 > self.log_tail
                || transaction <= previous_transaction
                || transaction > self.generation
            {
                return Err(FsError::CorruptMetadata);
            }
            let mut record = vec![0u8; blocks * block_size];
            self.read_chunks(bank_start + cursor, &mut record)?;
            let payload = &record[RECORD_HEADER_BYTES..RECORD_HEADER_BYTES + payload_len];
            if crc32c(payload) != payload_crc {
                return Err(FsError::CorruptMetadata);
            }
            match operation {
                1 => {
                    let node = decode_node(payload, self.max_name_bytes)?;
                    if let Some(old) = self.nodes.insert(node.id, node.clone()) {
                        if let Some(parent) = old.parent {
                            self.directory.remove(&(parent, old.name));
                        }
                    }
                    if let Some(parent) = node.parent {
                        if self
                            .directory
                            .insert((parent, node.name.clone()), node.id)
                            .is_some()
                        {
                            return Err(FsError::CorruptMetadata);
                        }
                    }
                }
                2 => {
                    if payload.len() != 16 {
                        return Err(FsError::CorruptMetadata);
                    }
                    let id = read_object_id(payload, 0)?;
                    if let Some(old) = self.nodes.remove(&id) {
                        if let Some(parent) = old.parent {
                            self.directory.remove(&(parent, old.name));
                        }
                    }
                }
                3 => {
                    if cursor != 0 {
                        return Err(FsError::CorruptMetadata);
                    }
                    let checkpoint = decode_checkpoint(payload, self.max_name_bytes)?;
                    self.nodes.clear();
                    self.directory.clear();
                    for node in checkpoint {
                        if self.nodes.insert(node.id, node.clone()).is_some() {
                            return Err(FsError::CorruptMetadata);
                        }
                        if let Some(parent) = node.parent {
                            if self
                                .directory
                                .insert((parent, node.name.clone()), node.id)
                                .is_some()
                            {
                                return Err(FsError::CorruptMetadata);
                            }
                        }
                    }
                }
                4 => {
                    let batch = decode_node_sequence(payload, self.max_name_bytes)?;
                    let mut batch_ids = BTreeSet::new();
                    let mut batch_names = BTreeSet::new();
                    for node in &batch {
                        if self.nodes.contains_key(&node.id)
                            || node.parent.is_none()
                            || !batch_ids.insert(node.id)
                            || !batch_names.insert((node.parent.unwrap(), node.name.clone()))
                            || self
                                .directory
                                .contains_key(&(node.parent.unwrap(), node.name.clone()))
                        {
                            return Err(FsError::CorruptMetadata);
                        }
                    }
                    for node in batch {
                        self.directory
                            .insert((node.parent.unwrap(), node.name.clone()), node.id);
                        self.nodes.insert(node.id, node);
                    }
                }
                _ => return Err(FsError::CorruptMetadata),
            }
            previous_transaction = transaction;
            cursor += blocks as u64;
        }
        Ok(())
    }

    fn rebuild_allocation_state(&mut self) -> Result<(), FsError> {
        let mut unique = BTreeSet::new();
        for node in self.nodes.values() {
            if node.id == ObjectId::ROOT {
                if node.parent.is_some() || !node.name.is_empty() {
                    return Err(FsError::CorruptMetadata);
                }
            } else {
                let parent = node.parent.ok_or(FsError::CorruptMetadata)?;
                if !matches!(self.nodes.get(&parent), Some(parent_node) if parent_node.kind == ObjectKind::Directory)
                {
                    return Err(FsError::CorruptMetadata);
                }
                let mut cursor = Some(parent);
                for _ in 0..=self.nodes.len() {
                    match cursor {
                        Some(candidate) if candidate == node.id => {
                            return Err(FsError::CorruptMetadata)
                        }
                        Some(candidate) => {
                            cursor = self.nodes.get(&candidate).and_then(|entry| entry.parent)
                        }
                        None => break,
                    }
                }
                if cursor.is_some() {
                    return Err(FsError::CorruptMetadata);
                }
            }
            if node.kind == ObjectKind::Directory
                && (!node.extents.is_empty() || !node.integrity.is_empty())
            {
                return Err(FsError::CorruptMetadata);
            }
            let expected_blocks: u64 = node.extents.iter().map(|extent| extent.blocks).sum();
            if expected_blocks != node.integrity.len() as u64 {
                return Err(FsError::CorruptMetadata);
            }
            for extent in &node.extents {
                *self.extent_references.entry(*extent).or_insert(0) += 1;
                unique.insert(*extent);
            }
        }
        for extent in unique {
            self.allocator.reserve(extent)?;
        }
        Ok(())
    }
}

fn decode_superblock(bytes: &[u8], expected_blocks: u64) -> Result<Superblock, FsError> {
    if bytes.len() < 112 || &bytes[0..8] != SUPER_MAGIC {
        return Err(FsError::CorruptSuperblock);
    }
    let version = u32::from_le_bytes(bytes[8..12].try_into().unwrap());
    if version != FORMAT_VERSION {
        return Err(FsError::UnsupportedFormat);
    }
    let stored_crc = u32::from_le_bytes(bytes[12..16].try_into().unwrap());
    let mut copy = bytes.to_vec();
    copy[12..16].fill(0);
    if crc32c(&copy) != stored_crc {
        return Err(FsError::CorruptSuperblock);
    }
    let block_size = u32::from_le_bytes(bytes[16..20].try_into().unwrap());
    let flags = u32::from_le_bytes(bytes[20..24].try_into().unwrap());
    if flags & !FLAG_ENCRYPTED != 0 {
        return Err(FsError::UnsupportedFormat);
    }
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&bytes[24..40]);
    let generation = u64::from_le_bytes(bytes[40..48].try_into().unwrap());
    let block_count = u64::from_le_bytes(bytes[48..56].try_into().unwrap());
    let journal_blocks = u64::from_le_bytes(bytes[56..64].try_into().unwrap());
    let log_tail = u64::from_le_bytes(bytes[64..72].try_into().unwrap());
    let next_object_low = u64::from_le_bytes(bytes[72..80].try_into().unwrap());
    let active_journal_bank = bytes[80];
    let max_name_bytes = u16::from_le_bytes(bytes[82..84].try_into().unwrap());
    let checkpoint_count = u64::from_le_bytes(bytes[88..96].try_into().unwrap());
    if generation == 0
        || block_count != expected_blocks
        || journal_blocks < 16
        || journal_blocks & 1 != 0
        || 2u64.saturating_add(journal_blocks) >= block_count
        || active_journal_bank > 1
        || log_tail > journal_blocks / 2
        || next_object_low < 2
        || max_name_bytes == 0
        || max_name_bytes > 1024
    {
        return Err(FsError::CorruptSuperblock);
    }
    Ok(Superblock {
        uuid,
        flags,
        block_size,
        block_count,
        journal_blocks,
        log_tail,
        generation,
        next_object_low,
        active_journal_bank,
        max_name_bytes,
        checkpoint_count,
    })
}

fn encode_checkpoint(nodes: &BTreeMap<ObjectId, FsNode>) -> Result<Vec<u8>, FsError> {
    if nodes.len() > u32::MAX as usize {
        return Err(FsError::FileTooLarge);
    }
    let mut output = Vec::new();
    output.extend_from_slice(&(nodes.len() as u32).to_le_bytes());
    for node in nodes.values() {
        let encoded = encode_node(node)?;
        if encoded.len() > u32::MAX as usize {
            return Err(FsError::FileTooLarge);
        }
        output.extend_from_slice(&(encoded.len() as u32).to_le_bytes());
        output.extend_from_slice(&encoded);
    }
    Ok(output)
}

fn encode_node_sequence(nodes: &[FsNode]) -> Result<Vec<u8>, FsError> {
    if nodes.len() > u32::MAX as usize {
        return Err(FsError::FileTooLarge);
    }
    let mut output = Vec::new();
    output.extend_from_slice(&(nodes.len() as u32).to_le_bytes());
    for node in nodes {
        let encoded = encode_node(node)?;
        if encoded.len() > u32::MAX as usize {
            return Err(FsError::FileTooLarge);
        }
        output.extend_from_slice(&(encoded.len() as u32).to_le_bytes());
        output.extend_from_slice(&encoded);
    }
    Ok(output)
}

fn decode_checkpoint(bytes: &[u8], max_name_bytes: u16) -> Result<Vec<FsNode>, FsError> {
    decode_node_sequence(bytes, max_name_bytes)
}

fn decode_node_sequence(bytes: &[u8], max_name_bytes: u16) -> Result<Vec<FsNode>, FsError> {
    let count = read_u32(bytes, 0)? as usize;
    if count > bytes.len().saturating_sub(4) / 4 {
        return Err(FsError::CorruptMetadata);
    }
    let mut cursor = 4usize;
    let mut nodes = Vec::new();
    nodes
        .try_reserve_exact(count)
        .map_err(|_| FsError::CorruptMetadata)?;
    for _ in 0..count {
        let length = read_u32(bytes, cursor)? as usize;
        cursor = cursor.checked_add(4).ok_or(FsError::CorruptMetadata)?;
        let end = cursor.checked_add(length).ok_or(FsError::CorruptMetadata)?;
        let encoded = bytes.get(cursor..end).ok_or(FsError::CorruptMetadata)?;
        nodes.push(decode_node(encoded, max_name_bytes)?);
        cursor = end;
    }
    if cursor != bytes.len() {
        return Err(FsError::CorruptMetadata);
    }
    Ok(nodes)
}

fn encode_node(node: &FsNode) -> Result<Vec<u8>, FsError> {
    if node.name.len() > u16::MAX as usize
        || node.extents.len() > u32::MAX as usize
        || node.integrity.len() > u32::MAX as usize
    {
        return Err(FsError::FileTooLarge);
    }
    let mut output = Vec::new();
    push_object_id(&mut output, node.id);
    output.push(node.parent.is_some() as u8);
    push_object_id(
        &mut output,
        node.parent.unwrap_or(ObjectId { high: 0, low: 0 }),
    );
    output.push(node.kind as u8);
    output.extend_from_slice(&node.generation.to_le_bytes());
    output.extend_from_slice(&node.size.to_le_bytes());
    output.extend_from_slice(&(node.name.len() as u16).to_le_bytes());
    output.extend_from_slice(&(node.extents.len() as u32).to_le_bytes());
    output.extend_from_slice(&(node.integrity.len() as u32).to_le_bytes());
    output.extend_from_slice(&node.name);
    for extent in &node.extents {
        output.extend_from_slice(&extent.start.to_le_bytes());
        output.extend_from_slice(&extent.blocks.to_le_bytes());
    }
    for integrity in &node.integrity {
        output.extend_from_slice(&integrity.physical_block.to_le_bytes());
        output.extend_from_slice(&integrity.transaction.to_le_bytes());
        output.extend_from_slice(&integrity.checksum.to_le_bytes());
        output.extend_from_slice(&integrity.tag);
    }
    Ok(output)
}

fn decode_node(bytes: &[u8], max_name_bytes: u16) -> Result<FsNode, FsError> {
    const FIXED: usize = 16 + 1 + 16 + 1 + 8 + 8 + 2 + 4 + 4;
    if bytes.len() < FIXED {
        return Err(FsError::CorruptMetadata);
    }
    let id = read_object_id(bytes, 0)?;
    let has_parent = bytes[16];
    if has_parent > 1 {
        return Err(FsError::CorruptMetadata);
    }
    let raw_parent = read_object_id(bytes, 17)?;
    let parent = (has_parent == 1).then_some(raw_parent);
    let kind = ObjectKind::decode(bytes[33])?;
    let generation = read_u64(bytes, 34)?;
    let size = read_u64(bytes, 42)?;
    let name_len = read_u16(bytes, 50)? as usize;
    let extent_count = read_u32(bytes, 52)? as usize;
    let integrity_count = read_u32(bytes, 56)? as usize;
    if name_len > max_name_bytes as usize || generation == 0 {
        return Err(FsError::CorruptMetadata);
    }
    let extent_bytes = extent_count
        .checked_mul(16)
        .ok_or(FsError::CorruptMetadata)?;
    let integrity_bytes = integrity_count
        .checked_mul(36)
        .ok_or(FsError::CorruptMetadata)?;
    let expected = FIXED
        .checked_add(name_len)
        .and_then(|value| value.checked_add(extent_bytes))
        .and_then(|value| value.checked_add(integrity_bytes))
        .ok_or(FsError::CorruptMetadata)?;
    if expected != bytes.len() {
        return Err(FsError::CorruptMetadata);
    }
    let name = bytes[FIXED..FIXED + name_len].to_vec();
    if parent.is_some() && (name.is_empty() || name.iter().any(|byte| *byte == 0 || *byte == b'/'))
    {
        return Err(FsError::CorruptMetadata);
    }
    let mut cursor = FIXED + name_len;
    let mut extents = Vec::with_capacity(extent_count);
    for _ in 0..extent_count {
        let start = read_u64(bytes, cursor)?;
        let blocks = read_u64(bytes, cursor + 8)?;
        if blocks == 0 || start.checked_add(blocks).is_none() {
            return Err(FsError::CorruptMetadata);
        }
        extents.push(Extent { start, blocks });
        cursor += 16;
    }
    let mut integrity = Vec::with_capacity(integrity_count);
    for _ in 0..integrity_count {
        let physical_block = read_u64(bytes, cursor)?;
        let transaction = read_u64(bytes, cursor + 8)?;
        let checksum = read_u32(bytes, cursor + 16)?;
        let mut tag = [0u8; 16];
        tag.copy_from_slice(&bytes[cursor + 20..cursor + 36]);
        integrity.push(BlockIntegrity {
            physical_block,
            transaction,
            checksum,
            tag,
        });
        cursor += 36;
    }
    let mut expected_blocks = Vec::with_capacity(integrity_count);
    for extent in &extents {
        expected_blocks.extend(extent.start..extent.start + extent.blocks);
    }
    if expected_blocks.len() != integrity.len()
        || expected_blocks
            .iter()
            .zip(&integrity)
            .any(|(block, metadata)| *block != metadata.physical_block)
    {
        return Err(FsError::CorruptMetadata);
    }
    Ok(FsNode {
        id,
        parent,
        name,
        kind,
        generation,
        size,
        extents,
        integrity,
    })
}

fn push_object_id(output: &mut Vec<u8>, id: ObjectId) {
    output.extend_from_slice(&id.high.to_le_bytes());
    output.extend_from_slice(&id.low.to_le_bytes());
}

fn read_object_id(bytes: &[u8], offset: usize) -> Result<ObjectId, FsError> {
    Ok(ObjectId {
        high: read_u64(bytes, offset)?,
        low: read_u64(bytes, offset + 8)?,
    })
}

fn read_u16(bytes: &[u8], offset: usize) -> Result<u16, FsError> {
    bytes
        .get(offset..offset + 2)
        .and_then(|slice| slice.try_into().ok())
        .map(u16::from_le_bytes)
        .ok_or(FsError::CorruptMetadata)
}

fn read_u32(bytes: &[u8], offset: usize) -> Result<u32, FsError> {
    bytes
        .get(offset..offset + 4)
        .and_then(|slice| slice.try_into().ok())
        .map(u32::from_le_bytes)
        .ok_or(FsError::CorruptMetadata)
}

fn read_u64(bytes: &[u8], offset: usize) -> Result<u64, FsError> {
    bytes
        .get(offset..offset + 8)
        .and_then(|slice| slice.try_into().ok())
        .map(u64::from_le_bytes)
        .ok_or(FsError::CorruptMetadata)
}

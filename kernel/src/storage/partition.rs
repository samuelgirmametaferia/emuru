//! Partition discovery without filesystem dispatch.
//!
//! GPT and MBR describe bounded byte ranges. Emuru preserves their type
//! identifiers verbatim and exposes each range as another `BlockDeviceObject`;
//! filesystems remain ordinary object consumers and no VFS is involved.

use crate::objects::{BlockDeviceObject, BlockError};
use crate::sync::IrqSafeSpinlock;
use alloc::sync::Arc;
use alloc::vec::Vec;

const MBR_SIGNATURE_OFFSET: usize = 510;
const MBR_ENTRY_OFFSET: usize = 446;
const MBR_ENTRY_SIZE: usize = 16;
const GPT_MIN_HEADER_SIZE: usize = 92;
const GPT_ENTRY_MIN_SIZE: usize = 128;
const MAX_GPT_ENTRIES: usize = 16_384;
const MAX_EBR_CHAIN: usize = 256;

/// On-disk byte order for Emuru's GPT filesystem type GUID
/// `9b56f8e4-3f4c-4f37-9e82-8db7e390a9d1`.
pub const EMURU_OBJECT_FS_TYPE_GUID: [u8; 16] = [
    0xe4, 0xf8, 0x56, 0x9b, 0x4c, 0x3f, 0x37, 0x4f, 0x9e, 0x82, 0x8d, 0xb7, 0xe3, 0x90, 0xa9, 0xd1,
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PartitionScheme {
    Gpt,
    Mbr,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PartitionType {
    /// Raw on-disk GUID bytes. Unknown types are deliberately retained.
    Gpt([u8; 16]),
    /// Raw MBR system identifier. Unknown values are deliberately retained.
    Mbr(u8),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PartitionDescriptor {
    pub index: u32,
    pub first_lba: u64,
    pub block_count: u64,
    pub partition_type: PartitionType,
    pub unique_guid: Option<[u8; 16]>,
    pub attributes: u64,
    pub name_utf16: Vec<u16>,
}

impl PartitionDescriptor {
    pub fn is_emuru_object_fs(&self) -> bool {
        self.partition_type == PartitionType::Gpt(EMURU_OBJECT_FS_TYPE_GUID)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PartitionError {
    Block(BlockError),
    NoPartitionTable,
    CorruptTable,
    UnsupportedAddressing,
    TooManyEntries,
}

impl From<BlockError> for PartitionError {
    fn from(value: BlockError) -> Self {
        Self::Block(value)
    }
}

pub struct PartitionTable {
    disk: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
    pub scheme: PartitionScheme,
    pub disk_guid: Option<[u8; 16]>,
    pub partitions: Vec<PartitionDescriptor>,
}

impl PartitionTable {
    /// Opens a descriptor as a typed, bounded block object. The requested
    /// logical block size is explicit so ObjectFS can use 4 KiB transactions
    /// over a namespace whose hardware sectors are 512 bytes.
    pub fn open(
        &self,
        descriptor: &PartitionDescriptor,
        logical_block_size: u32,
        read_only: bool,
    ) -> Result<BlockDeviceObject, BlockError> {
        BlockDeviceObject::new_slice(
            Arc::clone(&self.disk),
            descriptor.first_lba,
            descriptor.block_count,
            logical_block_size,
            read_only,
        )
    }
}

pub fn discover(
    disk: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
) -> Result<PartitionTable, PartitionError> {
    let (block_size, block_count) = {
        let disk = disk.lock();
        let geometry = disk.geometry();
        (geometry.logical_block_size as usize, geometry.block_count)
    };
    if block_size < 512 || block_count < 2 {
        return Err(PartitionError::NoPartitionTable);
    }
    let first = read_block(&disk, 0, block_size)?;
    if first[MBR_SIGNATURE_OFFSET..MBR_SIGNATURE_OFFSET + 2] != [0x55, 0xaa] {
        return Err(PartitionError::NoPartitionTable);
    }
    let protective = (0..4).any(|slot| first[MBR_ENTRY_OFFSET + slot * MBR_ENTRY_SIZE + 4] == 0xee);
    if protective {
        return discover_gpt(disk, block_size, block_count);
    }
    discover_mbr(disk, block_size, block_count, &first)
}

fn discover_gpt(
    disk: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
    block_size: usize,
    block_count: u64,
) -> Result<PartitionTable, PartitionError> {
    let primary = parse_gpt_header(&disk, 1, block_size, block_count);
    let header = match primary {
        Ok(header) => header,
        Err(_) => parse_gpt_header(&disk, block_count - 1, block_size, block_count)?,
    };
    let entry_bytes = (header.entry_count as usize)
        .checked_mul(header.entry_size as usize)
        .ok_or(PartitionError::CorruptTable)?;
    let entry_blocks = entry_bytes.div_ceil(block_size);
    let mut raw = Vec::new();
    raw.try_reserve_exact(entry_blocks.saturating_mul(block_size))
        .map_err(|_| PartitionError::TooManyEntries)?;
    raw.resize(entry_blocks.saturating_mul(block_size), 0);
    for block in 0..entry_blocks {
        let source = read_block(
            &disk,
            header
                .entry_lba
                .checked_add(block as u64)
                .ok_or(PartitionError::CorruptTable)?,
            block_size,
        )?;
        raw[block * block_size..(block + 1) * block_size].copy_from_slice(&source);
    }
    if crc32_ieee(&raw[..entry_bytes]) != header.entry_crc {
        return Err(PartitionError::CorruptTable);
    }

    let mut partitions = Vec::new();
    for index in 0..header.entry_count as usize {
        let offset = index * header.entry_size as usize;
        let entry = &raw[offset..offset + header.entry_size as usize];
        let mut type_guid = [0u8; 16];
        type_guid.copy_from_slice(&entry[0..16]);
        if type_guid == [0; 16] {
            continue;
        }
        let mut unique_guid = [0u8; 16];
        unique_guid.copy_from_slice(&entry[16..32]);
        let first_lba = le_u64(entry, 32)?;
        let last_lba = le_u64(entry, 40)?;
        if first_lba < header.first_usable
            || last_lba > header.last_usable
            || first_lba > last_lba
            || last_lba >= block_count
        {
            return Err(PartitionError::CorruptTable);
        }
        let block_count = last_lba
            .checked_sub(first_lba)
            .and_then(|span| span.checked_add(1))
            .ok_or(PartitionError::CorruptTable)?;
        let mut name_utf16 = Vec::new();
        let name_bytes = core::cmp::min(entry.len().saturating_sub(56), 72);
        for pair in entry[56..56 + name_bytes].chunks_exact(2) {
            let value = u16::from_le_bytes([pair[0], pair[1]]);
            if value == 0 {
                break;
            }
            name_utf16.push(value);
        }
        partitions.push(PartitionDescriptor {
            index: index as u32 + 1,
            first_lba,
            block_count,
            partition_type: PartitionType::Gpt(type_guid),
            unique_guid: Some(unique_guid),
            attributes: le_u64(entry, 48)?,
            name_utf16,
        });
    }
    reject_overlaps(&partitions)?;
    Ok(PartitionTable {
        disk,
        scheme: PartitionScheme::Gpt,
        disk_guid: Some(header.disk_guid),
        partitions,
    })
}

struct GptHeader {
    first_usable: u64,
    last_usable: u64,
    disk_guid: [u8; 16],
    entry_lba: u64,
    entry_count: u32,
    entry_size: u32,
    entry_crc: u32,
}

fn parse_gpt_header(
    disk: &Arc<IrqSafeSpinlock<BlockDeviceObject>>,
    lba: u64,
    block_size: usize,
    block_count: u64,
) -> Result<GptHeader, PartitionError> {
    let block = read_block(disk, lba, block_size)?;
    if block.get(0..8) != Some(b"EFI PART") {
        return Err(PartitionError::CorruptTable);
    }
    let header_size = le_u32(&block, 12)? as usize;
    if !(GPT_MIN_HEADER_SIZE..=block_size).contains(&header_size) {
        return Err(PartitionError::CorruptTable);
    }
    let expected_crc = le_u32(&block, 16)?;
    let mut checked = block[..header_size].to_vec();
    checked[16..20].fill(0);
    if crc32_ieee(&checked) != expected_crc || le_u64(&block, 24)? != lba {
        return Err(PartitionError::CorruptTable);
    }
    let alternate = le_u64(&block, 32)?;
    let first_usable = le_u64(&block, 40)?;
    let last_usable = le_u64(&block, 48)?;
    let entry_lba = le_u64(&block, 72)?;
    let entry_count = le_u32(&block, 80)?;
    let entry_size = le_u32(&block, 84)?;
    if alternate >= block_count
        || first_usable > last_usable
        || last_usable >= block_count
        || entry_count == 0
        || entry_count as usize > MAX_GPT_ENTRIES
        || entry_size < GPT_ENTRY_MIN_SIZE as u32
        || entry_size % 8 != 0
    {
        return Err(PartitionError::CorruptTable);
    }
    let entry_bytes = (entry_count as u64)
        .checked_mul(entry_size as u64)
        .ok_or(PartitionError::CorruptTable)?;
    let entry_blocks = entry_bytes.div_ceil(block_size as u64);
    if entry_lba == 0
        || entry_lba
            .checked_add(entry_blocks)
            .is_none_or(|end| end > block_count)
    {
        return Err(PartitionError::CorruptTable);
    }
    let mut disk_guid = [0u8; 16];
    disk_guid.copy_from_slice(&block[56..72]);
    Ok(GptHeader {
        first_usable,
        last_usable,
        disk_guid,
        entry_lba,
        entry_count,
        entry_size,
        entry_crc: le_u32(&block, 88)?,
    })
}

fn discover_mbr(
    disk: Arc<IrqSafeSpinlock<BlockDeviceObject>>,
    block_size: usize,
    block_count: u64,
    first: &[u8],
) -> Result<PartitionTable, PartitionError> {
    let mut partitions = Vec::new();
    let mut extended = None;
    for slot in 0..4 {
        let entry = &first[MBR_ENTRY_OFFSET + slot * MBR_ENTRY_SIZE
            ..MBR_ENTRY_OFFSET + (slot + 1) * MBR_ENTRY_SIZE];
        let kind = entry[4];
        let start = le_u32(entry, 8)? as u64;
        let count = le_u32(entry, 12)? as u64;
        if kind == 0 || count == 0 {
            continue;
        }
        if is_extended(kind) {
            if extended.replace((start, count)).is_some() {
                return Err(PartitionError::CorruptTable);
            }
            continue;
        }
        push_mbr_partition(
            &mut partitions,
            slot as u32 + 1,
            kind,
            start,
            count,
            block_count,
        )?;
    }

    if let Some((extended_base, extended_count)) = extended {
        let extended_end = extended_base
            .checked_add(extended_count)
            .ok_or(PartitionError::CorruptTable)?;
        if extended_base == 0 || extended_end > block_count {
            return Err(PartitionError::CorruptTable);
        }
        let mut ebr_lba = extended_base;
        let mut visited = Vec::new();
        for logical in 0..MAX_EBR_CHAIN {
            if visited.contains(&ebr_lba) {
                return Err(PartitionError::CorruptTable);
            }
            visited.push(ebr_lba);
            let ebr = read_block(&disk, ebr_lba, block_size)?;
            if ebr[MBR_SIGNATURE_OFFSET..MBR_SIGNATURE_OFFSET + 2] != [0x55, 0xaa] {
                return Err(PartitionError::CorruptTable);
            }
            let data = &ebr[MBR_ENTRY_OFFSET..MBR_ENTRY_OFFSET + MBR_ENTRY_SIZE];
            let kind = data[4];
            let relative = le_u32(data, 8)? as u64;
            let count = le_u32(data, 12)? as u64;
            if kind != 0 && count != 0 {
                let start = ebr_lba
                    .checked_add(relative)
                    .ok_or(PartitionError::CorruptTable)?;
                if start < extended_base
                    || start
                        .checked_add(count)
                        .is_none_or(|end| end > extended_end)
                {
                    return Err(PartitionError::CorruptTable);
                }
                push_mbr_partition(
                    &mut partitions,
                    logical as u32 + 5,
                    kind,
                    start,
                    count,
                    block_count,
                )?;
            }
            let link =
                &ebr[MBR_ENTRY_OFFSET + MBR_ENTRY_SIZE..MBR_ENTRY_OFFSET + 2 * MBR_ENTRY_SIZE];
            if link[4] == 0 || le_u32(link, 12)? == 0 {
                break;
            }
            if !is_extended(link[4]) {
                return Err(PartitionError::CorruptTable);
            }
            ebr_lba = extended_base
                .checked_add(le_u32(link, 8)? as u64)
                .ok_or(PartitionError::CorruptTable)?;
            if ebr_lba >= extended_end {
                return Err(PartitionError::CorruptTable);
            }
            if logical + 1 == MAX_EBR_CHAIN {
                return Err(PartitionError::TooManyEntries);
            }
        }
    }
    if partitions.is_empty() {
        return Err(PartitionError::NoPartitionTable);
    }
    reject_overlaps(&partitions)?;
    Ok(PartitionTable {
        disk,
        scheme: PartitionScheme::Mbr,
        disk_guid: None,
        partitions,
    })
}

fn push_mbr_partition(
    output: &mut Vec<PartitionDescriptor>,
    index: u32,
    kind: u8,
    first_lba: u64,
    block_count: u64,
    disk_blocks: u64,
) -> Result<(), PartitionError> {
    if first_lba == 0
        || first_lba
            .checked_add(block_count)
            .is_none_or(|end| end > disk_blocks)
    {
        return Err(PartitionError::CorruptTable);
    }
    output.push(PartitionDescriptor {
        index,
        first_lba,
        block_count,
        partition_type: PartitionType::Mbr(kind),
        unique_guid: None,
        attributes: 0,
        name_utf16: Vec::new(),
    });
    Ok(())
}

fn reject_overlaps(partitions: &[PartitionDescriptor]) -> Result<(), PartitionError> {
    for (index, left) in partitions.iter().enumerate() {
        let left_end = left
            .first_lba
            .checked_add(left.block_count)
            .ok_or(PartitionError::CorruptTable)?;
        for right in &partitions[index + 1..] {
            let right_end = right
                .first_lba
                .checked_add(right.block_count)
                .ok_or(PartitionError::CorruptTable)?;
            if left.first_lba < right_end && right.first_lba < left_end {
                return Err(PartitionError::CorruptTable);
            }
        }
    }
    Ok(())
}

fn read_block(
    disk: &Arc<IrqSafeSpinlock<BlockDeviceObject>>,
    lba: u64,
    block_size: usize,
) -> Result<Vec<u8>, PartitionError> {
    let mut bytes = alloc::vec![0u8; block_size];
    let mut disk = disk.lock();
    let generation = disk.media_generation();
    disk.read_blocks(generation, lba, &mut bytes)?;
    Ok(bytes)
}

fn is_extended(kind: u8) -> bool {
    matches!(kind, 0x05 | 0x0f | 0x85)
}

fn le_u32(bytes: &[u8], offset: usize) -> Result<u32, PartitionError> {
    let value = bytes
        .get(offset..offset + 4)
        .ok_or(PartitionError::CorruptTable)?;
    Ok(u32::from_le_bytes(value.try_into().unwrap()))
}

fn le_u64(bytes: &[u8], offset: usize) -> Result<u64, PartitionError> {
    let value = bytes
        .get(offset..offset + 8)
        .ok_or(PartitionError::CorruptTable)?;
    Ok(u64::from_le_bytes(value.try_into().unwrap()))
}

fn crc32_ieee(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &byte in bytes {
        crc ^= byte as u32;
        for _ in 0..8 {
            crc = (crc >> 1) ^ (0xedb8_8320 & (0u32.wrapping_sub(crc & 1)));
        }
    }
    !crc
}

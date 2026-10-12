//! Sparse, 64-bit extent allocation.
//!
//! Free space is indexed both by address and by size. Allocation and release
//! are O(log n) in the number of free extents and consume no memory merely
//! because a device is large (important for 256-TB and larger volumes).

use alloc::collections::{BTreeMap, BTreeSet};
use alloc::vec::Vec;

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub struct Extent {
    pub start: u64,
    pub blocks: u64,
}

impl Extent {
    pub fn end(self) -> Option<u64> {
        self.start.checked_add(self.blocks)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ExtentError {
    InvalidRange,
    OutOfSpace,
    Overlap,
}

pub struct ExtentAllocator {
    first_block: u64,
    end_block: u64,
    free_by_start: BTreeMap<u64, u64>,
    free_by_size: BTreeSet<(u64, u64)>,
    free_blocks: u64,
}

impl ExtentAllocator {
    pub fn new(first_block: u64, block_count: u64) -> Result<Self, ExtentError> {
        if block_count == 0 {
            return Err(ExtentError::InvalidRange);
        }
        let end_block = first_block
            .checked_add(block_count)
            .ok_or(ExtentError::InvalidRange)?;
        let mut free_by_start = BTreeMap::new();
        let mut free_by_size = BTreeSet::new();
        free_by_start.insert(first_block, block_count);
        free_by_size.insert((block_count, first_block));
        Ok(Self {
            first_block,
            end_block,
            free_by_start,
            free_by_size,
            free_blocks: block_count,
        })
    }

    pub const fn free_blocks(&self) -> u64 {
        self.free_blocks
    }
    pub const fn total_blocks(&self) -> u64 {
        self.end_block - self.first_block
    }
    pub fn free_extent_count(&self) -> usize {
        self.free_by_start.len()
    }

    /// Best-fit allocation avoids scanning the address tree and limits small
    /// holes. Alignment is caller-selected for controller/stripe geometry.
    pub fn allocate(&mut self, blocks: u64, alignment: u64) -> Result<Extent, ExtentError> {
        if blocks == 0 || alignment == 0 || !alignment.is_power_of_two() {
            return Err(ExtentError::InvalidRange);
        }
        let mut selected = None;
        for &(available, start) in self.free_by_size.range((blocks, 0)..) {
            let aligned = start
                .checked_add(alignment - 1)
                .map(|value| value & !(alignment - 1))
                .ok_or(ExtentError::InvalidRange)?;
            let padding = aligned - start;
            if available >= padding.saturating_add(blocks) {
                selected = Some((start, available, aligned));
                break;
            }
        }
        let (start, available, aligned) = selected.ok_or(ExtentError::OutOfSpace)?;
        self.remove_free(start, available);
        if aligned > start {
            self.insert_free(start, aligned - start);
        }
        let allocation_end = aligned + blocks;
        let old_end = start + available;
        if allocation_end < old_end {
            self.insert_free(allocation_end, old_end - allocation_end);
        }
        self.free_blocks -= blocks;
        Ok(Extent {
            start: aligned,
            blocks,
        })
    }

    /// Reserves a known-live extent while rebuilding allocation state at mount.
    pub fn reserve(&mut self, extent: Extent) -> Result<(), ExtentError> {
        let end = extent.end().ok_or(ExtentError::InvalidRange)?;
        if extent.blocks == 0 || extent.start < self.first_block || end > self.end_block {
            return Err(ExtentError::InvalidRange);
        }
        let (&free_start, &free_blocks) = self
            .free_by_start
            .range(..=extent.start)
            .next_back()
            .ok_or(ExtentError::Overlap)?;
        let free_end = free_start + free_blocks;
        if extent.start < free_start || end > free_end {
            return Err(ExtentError::Overlap);
        }
        self.remove_free(free_start, free_blocks);
        if extent.start > free_start {
            self.insert_free(free_start, extent.start - free_start);
        }
        if end < free_end {
            self.insert_free(end, free_end - end);
        }
        self.free_blocks -= extent.blocks;
        Ok(())
    }

    pub fn release(&mut self, extent: Extent) -> Result<(), ExtentError> {
        let mut start = extent.start;
        let mut blocks = extent.blocks;
        let end = extent.end().ok_or(ExtentError::InvalidRange)?;
        if blocks == 0 || start < self.first_block || end > self.end_block {
            return Err(ExtentError::InvalidRange);
        }

        if let Some((&previous_start, &previous_blocks)) =
            self.free_by_start.range(..start).next_back()
        {
            let previous_end = previous_start + previous_blocks;
            if previous_end > start {
                return Err(ExtentError::Overlap);
            }
            if previous_end == start {
                self.remove_free(previous_start, previous_blocks);
                start = previous_start;
                blocks += previous_blocks;
            }
        }
        if let Some((&next_start, &next_blocks)) = self.free_by_start.range(start..).next() {
            if start + blocks > next_start {
                return Err(ExtentError::Overlap);
            }
            if start + blocks == next_start {
                self.remove_free(next_start, next_blocks);
                blocks += next_blocks;
            }
        }
        self.insert_free(start, blocks);
        self.free_blocks += extent.blocks;
        Ok(())
    }

    pub fn fragmentation_score(&self) -> u32 {
        if self.free_blocks == 0 || self.free_by_start.len() <= 1 {
            return 0;
        }
        let largest = self
            .free_by_size
            .iter()
            .next_back()
            .map(|entry| entry.0)
            .unwrap_or(0);
        (((self.free_blocks - largest) as u128 * 10_000) / self.free_blocks as u128) as u32
    }

    pub fn free_extents(&self) -> Vec<Extent> {
        self.free_by_start
            .iter()
            .map(|(&start, &blocks)| Extent { start, blocks })
            .collect()
    }

    fn remove_free(&mut self, start: u64, blocks: u64) {
        self.free_by_start.remove(&start);
        self.free_by_size.remove(&(blocks, start));
    }

    fn insert_free(&mut self, start: u64, blocks: u64) {
        if blocks != 0 {
            self.free_by_start.insert(start, blocks);
            self.free_by_size.insert((blocks, start));
        }
    }
}

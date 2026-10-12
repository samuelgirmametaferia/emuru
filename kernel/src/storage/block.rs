//! Bounded block submission queues.
//!
//! Queues own request buffers so controller completion never references a
//! caller stack. Queue depth is explicit and cannot grow under pressure.

use crate::objects::{BlockDeviceObject, BlockError};
use alloc::collections::VecDeque;
use alloc::vec::Vec;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum BlockOperation {
    Read = 1,
    Write = 2,
    Flush = 3,
    Discard = 4,
}

#[derive(Debug)]
pub struct BlockRequest {
    pub id: u64,
    pub operation: BlockOperation,
    pub media_generation: u64,
    pub lba: u64,
    pub block_count: u64,
    pub buffer: Vec<u8>,
}

#[derive(Debug)]
pub struct BlockCompletion {
    pub id: u64,
    pub operation: BlockOperation,
    pub result: Result<u64, BlockError>,
    pub buffer: Vec<u8>,
}

pub struct BlockQueue {
    depth: usize,
    pending: VecDeque<BlockRequest>,
    completed: VecDeque<BlockCompletion>,
}

impl BlockQueue {
    pub fn new(depth: usize) -> Result<Self, BlockError> {
        if depth == 0 || depth > 65_536 {
            return Err(BlockError::InvalidGeometry);
        }
        Ok(Self {
            depth,
            pending: VecDeque::with_capacity(depth),
            completed: VecDeque::with_capacity(depth),
        })
    }

    pub const fn depth(&self) -> usize {
        self.depth
    }
    pub fn pending(&self) -> usize {
        self.pending.len()
    }
    pub fn completions(&self) -> usize {
        self.completed.len()
    }

    pub fn submit(&mut self, request: BlockRequest) -> Result<(), BlockError> {
        if self.pending.len() + self.completed.len() >= self.depth {
            return Err(BlockError::QueueFull);
        }
        if self
            .pending
            .iter()
            .any(|candidate| candidate.id == request.id)
            || self
                .completed
                .iter()
                .any(|candidate| candidate.id == request.id)
        {
            return Err(BlockError::UnknownRequest);
        }
        self.pending.push_back(request);
        Ok(())
    }

    /// Executes one request. Hardware adapters can replace this executor with
    /// their interrupt-driven submission path while retaining the queue ABI.
    pub fn process_one(&mut self, device: &mut BlockDeviceObject) -> bool {
        let Some(mut request) = self.pending.pop_front() else {
            return false;
        };
        let result = match request.operation {
            BlockOperation::Read => device
                .read_blocks(request.media_generation, request.lba, &mut request.buffer)
                .map(|_| 0),
            BlockOperation::Write => {
                device.write_blocks(request.media_generation, request.lba, &request.buffer)
            }
            BlockOperation::Flush => device.flush(request.media_generation),
            BlockOperation::Discard => device
                .discard(request.media_generation, request.lba, request.block_count)
                .map(|_| 0),
        };
        self.completed.push_back(BlockCompletion {
            id: request.id,
            operation: request.operation,
            result,
            buffer: request.buffer,
        });
        true
    }

    pub fn process_all(&mut self, device: &mut BlockDeviceObject) {
        while self.process_one(device) {}
    }

    pub fn take_completion(&mut self, id: u64) -> Result<BlockCompletion, BlockError> {
        let index = self
            .completed
            .iter()
            .position(|completion| completion.id == id)
            .ok_or(BlockError::UnknownRequest)?;
        Ok(self.completed.remove(index).unwrap())
    }
}

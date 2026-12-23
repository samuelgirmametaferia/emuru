//! Bounded capability-native IPC objects.

use crate::objects::EmuruObject;
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec;
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};

pub const TYPE_ID_CHANNEL: u16 = 0x0500;
pub const TYPE_ID_PIPE: u16 = 0x0501;
pub const TYPE_ID_EVENT: u16 = 0x0502;
pub const MAX_CHANNEL_MESSAGE: usize = 4096;
pub const MAX_TRANSFERRED_CAPABILITIES: usize = 4;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IpcError {
    InvalidCapacity,
    MessageTooLarge,
    QueueFull,
    WouldBlock,
    Closed,
}

#[derive(Debug)]
pub struct ChannelMessage {
    pub bytes: Box<[u8]>,
    pub capabilities: [u64; MAX_TRANSFERRED_CAPABILITIES],
    pub capability_count: u8,
}

#[derive(Debug)]
struct ChannelState {
    queue: VecDeque<ChannelMessage>,
    capacity: usize,
    closed: bool,
}

pub struct ChannelObject {
    state: IrqSafeSpinlock<ChannelState>,
}

impl ChannelObject {
    pub fn new(capacity: usize) -> Result<Self, IpcError> {
        if capacity == 0 || capacity > 65_536 {
            return Err(IpcError::InvalidCapacity);
        }
        Ok(Self {
            state: IrqSafeSpinlock::new(ChannelState {
                queue: VecDeque::with_capacity(capacity),
                capacity,
                closed: false,
            }),
        })
    }

    pub fn send(&self, bytes: &[u8], capabilities: &[u64]) -> Result<(), IpcError> {
        if bytes.len() > MAX_CHANNEL_MESSAGE || capabilities.len() > MAX_TRANSFERRED_CAPABILITIES {
            return Err(IpcError::MessageTooLarge);
        }
        let mut state = self.state.lock();
        if state.closed {
            return Err(IpcError::Closed);
        }
        if state.queue.len() == state.capacity {
            return Err(IpcError::QueueFull);
        }
        let mut transferred = [0u64; MAX_TRANSFERRED_CAPABILITIES];
        transferred[..capabilities.len()].copy_from_slice(capabilities);
        state.queue.push_back(ChannelMessage {
            bytes: bytes.into(),
            capabilities: transferred,
            capability_count: capabilities.len() as u8,
        });
        Ok(())
    }

    pub fn receive(&self) -> Result<ChannelMessage, IpcError> {
        let mut state = self.state.lock();
        if let Some(message) = state.queue.pop_front() {
            return Ok(message);
        }
        Err(if state.closed {
            IpcError::Closed
        } else {
            IpcError::WouldBlock
        })
    }
}

impl EmuruObject for ChannelObject {
    const TYPE_ID: u16 = TYPE_ID_CHANNEL;
    fn destroy(&mut self) {
        let mut state = self.state.lock();
        state.closed = true;
        state.queue.clear();
    }
}

#[derive(Debug)]
struct PipeState {
    bytes: Box<[u8]>,
    head: u64,
    tail: u64,
}

pub struct PipeObject {
    state: IrqSafeSpinlock<PipeState>,
    pins: AtomicU32,
    /// Who is asleep on this pipe.
    pub wake: crate::sleep::EventQueue,
    readers: AtomicU32,
    writers: AtomicU32,
}

impl PipeObject {
    pub fn new(capacity: usize) -> Result<Self, IpcError> {
        if capacity < 256 || capacity > 1024 * 1024 || !capacity.is_power_of_two() {
            return Err(IpcError::InvalidCapacity);
        }
        Ok(Self {
            state: IrqSafeSpinlock::new(PipeState {
                bytes: vec![0; capacity].into_boxed_slice(),
                head: 0,
                tail: 0,
            }),
            pins: AtomicU32::new(0),
            wake: crate::sleep::EventQueue::new(),
            readers: AtomicU32::new(1),
            writers: AtomicU32::new(1),
        })
    }

    pub fn write(&self, input: &[u8]) -> Result<usize, IpcError> {
        let mut state = self.state.lock();
        if self.readers.load(Ordering::Acquire) == 0 || self.writers.load(Ordering::Acquire) == 0 {
            return Err(IpcError::Closed);
        }
        let used = state.tail.wrapping_sub(state.head) as usize;
        let available = state.bytes.len().saturating_sub(used);
        if available == 0 {
            return Err(IpcError::WouldBlock);
        }
        let count = core::cmp::min(available, input.len());
        let capacity = state.bytes.len();
        let start = state.tail as usize & (capacity - 1);
        let first = core::cmp::min(count, capacity - start);
        state.bytes[start..start + first].copy_from_slice(&input[..first]);
        state.bytes[..count - first].copy_from_slice(&input[first..count]);
        state.tail = state.tail.wrapping_add(count as u64);
        Ok(count)
    }

    /// Data waiting, or the writer gone (a read would not block).
    pub fn readable(&self) -> bool {
        let state = self.state.lock();
        state.tail != state.head || self.writers.load(Ordering::Acquire) == 0
    }

    pub fn read(&self, output: &mut [u8]) -> Result<usize, IpcError> {
        let mut state = self.state.lock();
        let available = state.tail.wrapping_sub(state.head) as usize;
        if available == 0 {
            return Err(if self.writers.load(Ordering::Acquire) == 0 {
                IpcError::Closed
            } else {
                IpcError::WouldBlock
            });
        }
        let count = core::cmp::min(available, output.len());
        let capacity = state.bytes.len();
        let start = state.head as usize & (capacity - 1);
        let first = core::cmp::min(count, capacity - start);
        output[..first].copy_from_slice(&state.bytes[start..start + first]);
        output[first..count].copy_from_slice(&state.bytes[..count - first]);
        state.head = state.head.wrapping_add(count as u64);
        Ok(count)
    }

    pub(crate) fn pin_locked(&self) {
        self.pins.fetch_add(1, Ordering::AcqRel);
    }

    pub(crate) fn unpin(&self) {
        let previous = self.pins.fetch_sub(1, Ordering::AcqRel);
        debug_assert!(previous != 0);
    }

    pub(crate) fn add_reader(&self) {
        self.readers.fetch_add(1, Ordering::AcqRel);
    }

    pub(crate) fn close_rights(&self, rights: crate::objects::Rights) {
        if rights.contains(crate::objects::Rights::from_bits(1 << 0)) {
            let _ = self
                .readers
                .fetch_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                    count.checked_sub(1)
                });
        }
        if rights.contains(crate::objects::Rights::from_bits(1 << 1)) {
            let _ = self
                .writers
                .fetch_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                    count.checked_sub(1)
                });
        }
    }

    pub(crate) fn reclaimable(&self) -> bool {
        self.readers.load(Ordering::Acquire) == 0
            && self.writers.load(Ordering::Acquire) == 0
            && self.pins.load(Ordering::Acquire) == 0
    }
}

impl EmuruObject for PipeObject {
    const TYPE_ID: u16 = TYPE_ID_PIPE;
    fn destroy(&mut self) {
        let mut state = self.state.lock();
        self.readers.store(0, Ordering::Release);
        self.writers.store(0, Ordering::Release);
        state.bytes.fill(0);
    }
}

#[derive(Debug)]
pub struct EventObject {
    sequence: AtomicU64,
    signals: AtomicU64,
}

impl EventObject {
    pub const fn new() -> Self {
        Self {
            sequence: AtomicU64::new(1),
            signals: AtomicU64::new(0),
        }
    }

    pub fn signal(&self, bits: u64) -> u64 {
        self.signals.fetch_or(bits, Ordering::AcqRel);
        self.sequence.fetch_add(1, Ordering::Release) + 1
    }

    pub fn observe(&self) -> (u64, u64) {
        (
            self.sequence.load(Ordering::Acquire),
            self.signals.load(Ordering::Acquire),
        )
    }

    pub fn consume(&self, bits: u64) -> u64 {
        self.signals.fetch_and(!bits, Ordering::AcqRel) & bits
    }
}

impl EmuruObject for EventObject {
    const TYPE_ID: u16 = TYPE_ID_EVENT;
    fn destroy(&mut self) {
        self.signals.store(0, Ordering::Release);
        self.sequence.fetch_add(1, Ordering::AcqRel);
    }
}

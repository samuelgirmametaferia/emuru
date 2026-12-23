//! Intel 8254x and 8257x gigabit Ethernet.
//!
//! Register-level driver using legacy descriptors, which every part in the
//! family accepts. Interrupts stay masked: the stack polls, and the timer
//! peeks at the next descriptor's DONE bit when somebody is asleep waiting
//! for a packet. Run against QEMU's 82540EM (`-device e1000`) and 82574L
//! (`-device e1000e`); the other ids below share their register layout.

use super::pci::{self, PciFunction};
use super::virtio_net::{DmaRegion, NetDmaDomain, VirtioNetError as Error};
use crate::memory;
use crate::sync::Spinlock;
use alloc::vec::Vec;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, AtomicPtr, Ordering};

const INTEL: u16 = 0x8086;
const DEVICES: [(u16, &str); 6] = [
    (0x100e, "82540EM"),
    (0x100f, "82545EM"),
    (0x10d3, "82574L"),
    (0x10a4, "82571EB"),
    (0x107d, "82572EI"),
    (0x150c, "82583V"),
];

const CTRL: usize = 0x0000;
const STATUS: usize = 0x0008;
const EERD: usize = 0x0014;
const ICR: usize = 0x00c0;
const IMC: usize = 0x00d8;
const RCTL: usize = 0x0100;
const TCTL: usize = 0x0400;
const TIPG: usize = 0x0410;
const RX_RING: usize = 0x2800;
const TX_RING: usize = 0x3800;
const RING_HIGH: usize = 0x04;
const RING_LENGTH: usize = 0x08;
const RING_HEAD: usize = 0x10;
const RING_TAIL: usize = 0x18;
const MULTICAST: usize = 0x5200;
const RAL0: usize = 0x5400;
const RAH0: usize = 0x5404;
const REGISTER_BYTES: usize = 128 * 1024;

const CTRL_LINK_RESET: u32 = 1 << 3;
const CTRL_AUTO_SPEED: u32 = 1 << 5;
const CTRL_LINK_UP: u32 = 1 << 6;
const CTRL_PHY_RESET: u32 = 1 << 31;
const CTRL_RESET: u32 = 1 << 26;
const STATUS_LINK: u32 = 1 << 1;
const RCTL_ENABLE: u32 = 1 << 1;
const RCTL_BROADCAST: u32 = 1 << 15;
const RCTL_STRIP_CRC: u32 = 1 << 26;
const TCTL_ENABLE: u32 = 1 << 1;
const TCTL_PAD_SHORT: u32 = 1 << 3;

const DEPTH: usize = 128;
const BUFFER: usize = 2048;
const DONE: u8 = 1;
const END_OF_PACKET: u8 = 2;
/// End of packet, insert CRC, report status.
const TX_COMMAND: u8 = 1 | 2 | 8;
const POLL_LIMIT: usize = 20_000_000;

#[repr(C)]
struct RxDescriptor {
    address: u64,
    length: u16,
    checksum: u16,
    status: u8,
    errors: u8,
    special: u16,
}

#[repr(C)]
struct TxDescriptor {
    address: u64,
    length: u16,
    checksum_offset: u8,
    command: u8,
    status: u8,
    checksum_start: u8,
    special: u16,
}

#[derive(Clone, Copy)]
struct Registers(*mut u8);

impl Registers {
    unsafe fn read(self, offset: usize) -> u32 {
        read_volatile(self.0.add(offset) as *const u32)
    }

    unsafe fn write(self, offset: usize, value: u32) {
        write_volatile(self.0.add(offset) as *mut u32, value);
    }
}

struct Adapter {
    registers: Registers,
    rx: DmaRegion,
    rx_buffers: DmaRegion,
    tx: DmaRegion,
    tx_buffers: DmaRegion,
    rx_next: usize,
    tx_next: usize,
    _domain: Option<NetDmaDomain>,
}
unsafe impl Send for Adapter {}

static ADAPTER: Spinlock<Option<Adapter>> = Spinlock::new(None);
/// Status byte of the descriptor the hardware fills next.
static NEXT_STATUS: AtomicPtr<u8> = AtomicPtr::new(core::ptr::null_mut());

impl Adapter {
    unsafe fn rx_descriptor(&self, index: usize) -> *mut RxDescriptor {
        (self.rx.pointer as *mut RxDescriptor).add(index)
    }

    unsafe fn tx_descriptor(&self, index: usize) -> *mut TxDescriptor {
        (self.tx.pointer as *mut TxDescriptor).add(index)
    }

    unsafe fn publish_next(&self) {
        let status = core::ptr::addr_of_mut!((*self.rx_descriptor(self.rx_next)).status);
        NEXT_STATUS.store(status, Ordering::Release);
    }

    unsafe fn start(&mut self, mac: [u8; 6]) {
        let r = self.registers;
        for index in 0..DEPTH {
            (*self.rx_descriptor(index)).address =
                self.rx_buffers.device_address + (index * BUFFER) as u64;
            // An unused transmit slot reads as finished.
            (*self.tx_descriptor(index)).status = DONE;
        }
        for (base, ring) in [(RX_RING, &self.rx), (TX_RING, &self.tx)] {
            r.write(base, ring.device_address as u32);
            r.write(base + RING_HIGH, (ring.device_address >> 32) as u32);
            r.write(base + RING_LENGTH, (DEPTH * 16) as u32);
            r.write(base + RING_HEAD, 0);
            r.write(base + RING_TAIL, 0);
        }
        r.write(RAL0, u32::from_le_bytes([mac[0], mac[1], mac[2], mac[3]]));
        r.write(RAH0, u16::from_le_bytes([mac[4], mac[5]]) as u32 | 1 << 31);
        for index in 0..128 {
            r.write(MULTICAST + index * 4, 0);
        }
        // Collision threshold and distance, and inter-packet gaps, as the
        // manual gives them for full-duplex copper.
        r.write(TIPG, 10 | 8 << 10 | 6 << 20);
        r.write(TCTL, TCTL_ENABLE | TCTL_PAD_SHORT | 0x0f << 4 | 0x40 << 12);
        self.publish_next();
        r.write(RCTL, RCTL_ENABLE | RCTL_BROADCAST | RCTL_STRIP_CRC);
        // One slot stays empty so that a full ring differs from an empty one.
        r.write(RX_RING + RING_TAIL, (DEPTH - 1) as u32);
    }

    unsafe fn transmit(&mut self, frame: &[u8]) -> Result<(), Error> {
        if frame.len() > BUFFER {
            return Err(Error::FrameTooLarge);
        }
        let slot = self.tx_next;
        let descriptor = self.tx_descriptor(slot);
        let status = core::ptr::addr_of_mut!((*descriptor).status);
        // The slot is still in flight only when the whole ring is queued.
        let mut polls = 0;
        while read_volatile(status) & DONE == 0 {
            polls += 1;
            if polls > POLL_LIMIT {
                return Err(Error::Timeout);
            }
            core::hint::spin_loop();
        }
        core::ptr::copy_nonoverlapping(
            frame.as_ptr(),
            self.tx_buffers.pointer.add(slot * BUFFER),
            frame.len(),
        );
        write_volatile(
            descriptor,
            TxDescriptor {
                address: self.tx_buffers.device_address + (slot * BUFFER) as u64,
                length: frame.len() as u16,
                checksum_offset: 0,
                command: TX_COMMAND,
                status: 0,
                checksum_start: 0,
                special: 0,
            },
        );
        fence(Ordering::SeqCst);
        self.tx_next = (slot + 1) % DEPTH;
        self.registers
            .write(TX_RING + RING_TAIL, self.tx_next as u32);
        Ok(())
    }

    unsafe fn receive(&mut self, output: &mut Vec<Vec<u8>>) {
        let mut last = None;
        while output.len() < DEPTH {
            let index = self.rx_next;
            let descriptor = self.rx_descriptor(index);
            let status = read_volatile(core::ptr::addr_of!((*descriptor).status));
            if status & DONE == 0 {
                break;
            }
            fence(Ordering::Acquire);
            let length = read_volatile(core::ptr::addr_of!((*descriptor).length)) as usize;
            let errors = read_volatile(core::ptr::addr_of!((*descriptor).errors));
            if status & END_OF_PACKET != 0 && errors == 0 && length <= BUFFER {
                output.push(
                    core::slice::from_raw_parts(
                        self.rx_buffers.pointer.add(index * BUFFER),
                        length,
                    )
                    .to_vec(),
                );
            }
            write_volatile(core::ptr::addr_of_mut!((*descriptor).status), 0);
            last = Some(index);
            self.rx_next = (index + 1) % DEPTH;
        }
        if let Some(index) = last {
            self.publish_next();
            fence(Ordering::SeqCst);
            self.registers.write(RX_RING + RING_TAIL, index as u32);
        }
    }
}

pub fn transmit(frame: &[u8]) -> Result<(), Error> {
    match ADAPTER.lock().as_mut() {
        Some(adapter) => unsafe { adapter.transmit(frame) },
        None => Err(Error::DeviceUnavailable),
    }
}

pub fn poll_receive() {
    let mut frames = Vec::new();
    if let Some(adapter) = ADAPTER.lock().as_mut() {
        unsafe { adapter.receive(&mut frames) };
    }
    for frame in frames {
        crate::net::ingest_ethernet(&frame);
    }
}

pub fn rx_pending() -> bool {
    let status = NEXT_STATUS.load(Ordering::Acquire);
    !status.is_null() && unsafe { read_volatile(status) } & DONE != 0
}

/// The permanent address: loaded into RAL/RAH at reset on most parts, read
/// from the EEPROM on those that leave it zero.
unsafe fn read_mac(r: Registers) -> Option<[u8; 6]> {
    let low = r.read(RAL0).to_le_bytes();
    let high = r.read(RAH0).to_le_bytes();
    let loaded = [low[0], low[1], low[2], low[3], high[0], high[1]];
    if loaded != [0; 6] && loaded != [0xff; 6] {
        return Some(loaded);
    }
    let mut mac = [0u8; 6];
    for word in 0..3u32 {
        r.write(EERD, word << 8 | 1);
        let mut polls = 0;
        let value = loop {
            let value = r.read(EERD);
            if value & 1 << 4 != 0 {
                break value >> 16;
            }
            polls += 1;
            if polls > 100_000 {
                return None;
            }
            core::hint::spin_loop();
        };
        mac[word as usize * 2] = value as u8;
        mac[word as usize * 2 + 1] = (value >> 8) as u8;
    }
    Some(mac)
}

fn find() -> Option<(PciFunction, &'static str)> {
    DEVICES.iter().find_map(|(id, name)| {
        pci::find_vendor_device(INTEL, *id).map(|function| (function, *name))
    })
}

pub unsafe fn probe() -> Result<bool, Error> {
    let Some((function, name)) = find() else {
        return Ok(false);
    };
    let bar = function.memory_bar(0).ok_or(Error::InvalidBar)?;
    if (bar.size as usize) < REGISTER_BYTES {
        return Err(Error::InvalidBar);
    }
    let base = memory::vmm::map_mmio(bar.physical_address, REGISTER_BYTES)
        .map_err(|_| Error::MapFailed)?;
    let domain = NetDmaDomain::attach(function)?;
    let id = domain.as_ref().map(|d| d.id);
    function.enable_memory_and_bus_mastering();

    let r = Registers(base);
    r.write(IMC, u32::MAX);
    r.write(RCTL, 0);
    r.write(TCTL, 0);
    r.write(CTRL, r.read(CTRL) | CTRL_RESET);
    let mut polls = 0;
    while r.read(CTRL) & CTRL_RESET != 0 {
        polls += 1;
        if polls > 1_000_000 {
            return Err(Error::Timeout);
        }
        core::hint::spin_loop();
    }
    // Reset unmasks nothing, but it may leave causes pending.
    r.write(IMC, u32::MAX);
    let _ = r.read(ICR);
    r.write(
        CTRL,
        (r.read(CTRL) | CTRL_LINK_UP | CTRL_AUTO_SPEED) & !(CTRL_LINK_RESET | CTRL_PHY_RESET),
    );
    let mac = read_mac(r).ok_or(Error::Timeout)?;

    let mut adapter = Adapter {
        registers: r,
        rx: DmaRegion::new(DEPTH * 16, id)?,
        rx_buffers: DmaRegion::new(DEPTH * BUFFER, id)?,
        tx: DmaRegion::new(DEPTH * 16, id)?,
        tx_buffers: DmaRegion::new(DEPTH * BUFFER, id)?,
        rx_next: 0,
        tx_next: 0,
        _domain: domain,
    };
    adapter.start(mac);
    crate::net::set_link(mac, true);
    crate::serial_log!(
        "e1000: {} ready mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} link={} DMA={}",
        name,
        mac[0],
        mac[1],
        mac[2],
        mac[3],
        mac[4],
        mac[5],
        if r.read(STATUS) & STATUS_LINK != 0 {
            "up"
        } else {
            "negotiating"
        },
        if id.is_some() {
            "IOMMU-isolated"
        } else {
            "trusted-physical"
        }
    );
    *ADAPTER.lock() = Some(adapter);
    Ok(true)
}

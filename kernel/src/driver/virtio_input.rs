//! VirtIO input (modern PCI): absolute tablets, mice and keyboards.
//!
//! The driver posts a ring of 8-byte event buffers and polls the used ring
//! from the timer tick and from the compositor's input wait, so it needs no
//! interrupt routing. Events are translated into `crate::events`.

use super::pci::{self, PciFunction};
use crate::memory;
use crate::sync::IrqSafeSpinlock;
use alloc::vec::Vec;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, Ordering};

const VIRTIO_VENDOR: u16 = 0x1af4;
const VIRTIO_INPUT_DEVICE: u16 = 0x1052;
const CAP_VENDOR: u8 = 0x09;
const CFG_COMMON: u8 = 1;
const CFG_NOTIFY: u8 = 2;
const CFG_DEVICE: u8 = 4;
const QUEUE_SIZE: u16 = 64;
const NO_VECTOR: u16 = 0xffff;

const EV_SYN: u16 = 0;
const EV_KEY: u16 = 1;
const EV_REL: u16 = 2;
const EV_ABS: u16 = 3;
const ABS_X: u16 = 0;
const ABS_Y: u16 = 1;
const REL_X: u16 = 0;
const REL_Y: u16 = 1;
const REL_WHEEL: u16 = 8;
const BTN_LEFT: u16 = 0x110;
const BTN_RIGHT: u16 = 0x111;
const BTN_MIDDLE: u16 = 0x112;

struct Device {
    rings: *mut u8,
    buffers: *mut u8,
    buffers_physical: u64,
    notify: *mut u16,
    used_index: u16,
    available_index: u16,
    abs_max: [i32; 2],
    pending_abs: [Option<i32>; 2],
    pending_rel: [i32; 2],
}

unsafe impl Send for Device {}

static DEVICES: IrqSafeSpinlock<Vec<Device>> = IrqSafeSpinlock::new(Vec::new());

const DESC_OFFSET: usize = 0;
const AVAIL_OFFSET: usize = QUEUE_SIZE as usize * 16;
const USED_OFFSET: usize = (AVAIL_OFFSET + 6 + QUEUE_SIZE as usize * 2 + 3) & !3;

#[derive(Clone, Copy)]
struct Region {
    pointer: *mut u8,
    length: usize,
}

unsafe fn region_for(function: PciFunction, offset: u8) -> Option<Region> {
    let bar_index = function.read_u8(offset.wrapping_add(4));
    let cap_offset = function.read_u32(offset.wrapping_add(8)) as u64;
    let cap_length = function.read_u32(offset.wrapping_add(12)) as u64;
    let bar = function.memory_bar(bar_index)?;
    if cap_length == 0 || cap_offset + cap_length > bar.size {
        return None;
    }
    let pointer =
        memory::vmm::map_mmio(bar.physical_address + cap_offset, cap_length as usize).ok()?;
    Some(Region {
        pointer,
        length: cap_length as usize,
    })
}

unsafe fn w8(region: Region, offset: usize, value: u8) {
    write_volatile(region.pointer.add(offset), value);
}
unsafe fn r8(region: Region, offset: usize) -> u8 {
    read_volatile(region.pointer.add(offset))
}
unsafe fn w16(region: Region, offset: usize, value: u16) {
    write_volatile(region.pointer.add(offset) as *mut u16, value);
}
unsafe fn r16(region: Region, offset: usize) -> u16 {
    read_volatile(region.pointer.add(offset) as *const u16)
}
unsafe fn w32(region: Region, offset: usize, value: u32) {
    write_volatile(region.pointer.add(offset) as *mut u32, value);
}
unsafe fn r32(region: Region, offset: usize) -> u32 {
    read_volatile(region.pointer.add(offset) as *const u32)
}
unsafe fn w64(region: Region, offset: usize, value: u64) {
    w32(region, offset, value as u32);
    w32(region, offset + 4, (value >> 32) as u32);
}

/// Reads the device name and absolute-axis ranges from device config.
unsafe fn query(device_cfg: Region, select: u8, subsel: u8, out: &mut [u8]) -> usize {
    w8(device_cfg, 0, select);
    w8(device_cfg, 1, subsel);
    let size = r8(device_cfg, 2) as usize;
    let count = size.min(out.len()).min(device_cfg.length.saturating_sub(8));
    for (index, byte) in out.iter_mut().take(count).enumerate() {
        *byte = r8(device_cfg, 8 + index);
    }
    count
}

unsafe fn attach(function: PciFunction) -> Result<Device, &'static str> {
    let mut common = None;
    let mut notify = None;
    let mut device_cfg = None;
    let mut multiplier = 0u32;
    for capability in function.capabilities()? {
        if capability.id != CAP_VENDOR {
            continue;
        }
        let kind = function.read_u8(capability.offset.wrapping_add(3));
        match kind {
            CFG_COMMON => common = region_for(function, capability.offset),
            CFG_NOTIFY => {
                multiplier = function.read_u32(capability.offset.wrapping_add(16));
                notify = region_for(function, capability.offset);
            }
            CFG_DEVICE => device_cfg = region_for(function, capability.offset),
            _ => {}
        }
    }
    let common = common.ok_or("virtio-input: no common config")?;
    let notify_region = notify.ok_or("virtio-input: no notify config")?;
    let device_cfg = device_cfg.ok_or("virtio-input: no device config")?;
    function.enable_memory_and_bus_mastering();

    w8(common, 20, 0);
    let mut spins = 0;
    while r8(common, 20) != 0 {
        spins += 1;
        if spins > 1_000_000 {
            return Err("virtio-input: reset timeout");
        }
        core::hint::spin_loop();
    }
    w8(common, 20, 1 | 2);
    w32(common, 0, 1);
    if r32(common, 4) & 1 == 0 {
        return Err("virtio-input: VERSION_1 missing");
    }
    w32(common, 8, 0);
    w32(common, 12, 0);
    w32(common, 8, 1);
    w32(common, 12, 1); // VIRTIO_F_VERSION_1
    w8(common, 20, 1 | 2 | 8);
    if r8(common, 20) & 8 == 0 {
        return Err("virtio-input: features rejected");
    }
    w16(common, 16, NO_VECTOR);

    let rings_physical = memory::pmm::allocate_frame(0)
        .ok_or("virtio-input: no memory")?
        .as_u64();
    let buffers_physical = memory::pmm::allocate_frame(0)
        .ok_or("virtio-input: no memory")?
        .as_u64();
    let hhdm = memory::vmm::get_hhdm_offset();
    let rings = (hhdm + rings_physical) as *mut u8;
    let buffers = (hhdm + buffers_physical) as *mut u8;
    core::ptr::write_bytes(rings, 0, 4096);
    core::ptr::write_bytes(buffers, 0, 4096);

    w16(common, 22, 0); // event queue
    let offered = r16(common, 24);
    if offered < QUEUE_SIZE {
        return Err("virtio-input: queue too small");
    }
    w16(common, 24, QUEUE_SIZE);
    w16(common, 26, NO_VECTOR);
    w64(common, 32, rings_physical + DESC_OFFSET as u64);
    w64(common, 40, rings_physical + AVAIL_OFFSET as u64);
    w64(common, 48, rings_physical + USED_OFFSET as u64);
    let notify_offset = r16(common, 30) as usize * multiplier as usize;
    if notify_offset + 2 > notify_region.length {
        return Err("virtio-input: bad notify offset");
    }
    for index in 0..QUEUE_SIZE as usize {
        let descriptor = rings.add(DESC_OFFSET + index * 16);
        write_volatile(descriptor as *mut u64, buffers_physical + index as u64 * 8);
        write_volatile(descriptor.add(8) as *mut u32, 8);
        write_volatile(descriptor.add(12) as *mut u16, 2); // WRITE
        write_volatile(descriptor.add(14) as *mut u16, 0);
        write_volatile(
            rings.add(AVAIL_OFFSET + 4 + index * 2) as *mut u16,
            index as u16,
        );
    }
    fence(Ordering::Release);
    write_volatile(rings.add(AVAIL_OFFSET + 2) as *mut u16, QUEUE_SIZE);
    w16(common, 28, 1);
    w8(common, 20, 1 | 2 | 4 | 8);
    let notify = notify_region.pointer.add(notify_offset) as *mut u16;
    write_volatile(notify, 0);

    let mut name = [0u8; 64];
    let length = query(device_cfg, 0x01, 0, &mut name);
    let mut abs_max = [32767i32; 2];
    for axis in 0..2u8 {
        let mut info = [0u8; 20];
        if query(device_cfg, 0x12, axis, &mut info) >= 8 {
            let max = i32::from_le_bytes([info[4], info[5], info[6], info[7]]);
            if max > 0 {
                abs_max[axis as usize] = max;
            }
        }
    }
    crate::serial_log!(
        "virtio-input: {} ready (abs range {}x{})",
        core::str::from_utf8(&name[..length]).unwrap_or("device"),
        abs_max[0],
        abs_max[1]
    );
    Ok(Device {
        rings,
        buffers,
        buffers_physical,
        notify,
        used_index: 0,
        available_index: QUEUE_SIZE,
        abs_max,
        pending_abs: [None, None],
        pending_rel: [0, 0],
    })
}

pub fn probe() {
    let functions = pci::find_all_vendor_device(VIRTIO_VENDOR, VIRTIO_INPUT_DEVICE);
    let mut devices = DEVICES.lock();
    for function in functions {
        match unsafe { attach(function) } {
            Ok(device) => devices.push(device),
            Err(error) => crate::serial_log!("virtio-input: {}", error),
        }
    }
}

fn handle(device: &mut Device, kind: u16, code: u16, value: i32) {
    match kind {
        EV_ABS if code == ABS_X || code == ABS_Y => {
            device.pending_abs[code as usize] = Some(value);
        }
        EV_REL if code == REL_X || code == REL_Y => {
            device.pending_rel[code as usize] += value;
        }
        EV_REL if code == REL_WHEEL => crate::events::wheel(value),
        EV_KEY if code == BTN_LEFT => crate::events::button(crate::events::BUTTON_LEFT, value != 0),
        EV_KEY if code == BTN_RIGHT => {
            crate::events::button(crate::events::BUTTON_RIGHT, value != 0)
        }
        EV_KEY if code == BTN_MIDDLE => {
            crate::events::button(crate::events::BUTTON_MIDDLE, value != 0)
        }
        EV_KEY if code < 0x100 => crate::events::key(code, value),
        EV_SYN => {
            let (width, height) = crate::display::info()
                .map(|info| (info.width as i64, info.height as i64))
                .unwrap_or((1920, 1080));
            if device.pending_abs[0].is_some() || device.pending_abs[1].is_some() {
                let (old_x, old_y) = crate::events::pointer();
                let x = device.pending_abs[0]
                    .map(|v| (v as i64 * (width - 1) / device.abs_max[0].max(1) as i64) as i32)
                    .unwrap_or(old_x);
                let y = device.pending_abs[1]
                    .map(|v| (v as i64 * (height - 1) / device.abs_max[1].max(1) as i64) as i32)
                    .unwrap_or(old_y);
                crate::events::pointer_to(x, y);
                device.pending_abs = [None, None];
            }
            if device.pending_rel != [0, 0] {
                crate::events::pointer_by(device.pending_rel[0], device.pending_rel[1]);
                device.pending_rel = [0, 0];
            }
        }
        _ => {}
    }
}

/// Drains completed event buffers. Safe to call from any context.
pub fn poll() {
    let Some(mut devices) = DEVICES.try_lock() else {
        return;
    };
    for device in devices.iter_mut() {
        unsafe {
            let mut recycled = false;
            loop {
                let used = read_volatile(device.rings.add(USED_OFFSET + 2) as *const u16);
                if used == device.used_index {
                    break;
                }
                fence(Ordering::Acquire);
                let slot = (device.used_index % QUEUE_SIZE) as usize;
                let id = read_volatile(device.rings.add(USED_OFFSET + 4 + slot * 8) as *const u32)
                    as usize
                    % QUEUE_SIZE as usize;
                let event = device.buffers.add(id * 8);
                let kind = read_volatile(event as *const u16);
                let code = read_volatile(event.add(2) as *const u16);
                let value = read_volatile(event.add(4) as *const i32);
                device.used_index = device.used_index.wrapping_add(1);
                handle(device, kind, code, value);
                let available_slot = (device.available_index % QUEUE_SIZE) as usize;
                write_volatile(
                    device.rings.add(AVAIL_OFFSET + 4 + available_slot * 2) as *mut u16,
                    id as u16,
                );
                device.available_index = device.available_index.wrapping_add(1);
                recycled = true;
            }
            if recycled {
                fence(Ordering::Release);
                write_volatile(
                    device.rings.add(AVAIL_OFFSET + 2) as *mut u16,
                    device.available_index,
                );
                write_volatile(device.notify, 0);
            }
        }
    }
    let _ = devices.first().map(|device| device.buffers_physical);
}

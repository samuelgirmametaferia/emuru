//! Native VMware SVGA II 2D command backend.
//!
//! This is deliberately a small, hardware-facing renderer rather than a raw
//! userspace escape hatch. The display service clips and validates geometry;
//! this module translates only bounded rectangle fills into FIFO commands and
//! synchronizes them before later software drawing can observe the scanout.

use super::pci::{self, PciFunction};
use crate::memory;
use crate::sync::IrqSafeSpinlock;
use core::arch::asm;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{fence, Ordering};

const VMWARE_VENDOR_ID: u16 = 0x15ad;
const VMWARE_SVGA_II_DEVICE_ID: u16 = 0x0405;

const SVGA_INDEX_PORT: u16 = 0;
const SVGA_VALUE_PORT: u16 = 1;
const SVGA_ID_2: u32 = 0x9000_0002;

const SVGA_REG_ID: u32 = 0;
const SVGA_REG_ENABLE: u32 = 1;
const SVGA_REG_WIDTH: u32 = 2;
const SVGA_REG_HEIGHT: u32 = 3;
const SVGA_REG_BITS_PER_PIXEL: u32 = 7;
const SVGA_REG_RED_MASK: u32 = 9;
const SVGA_REG_GREEN_MASK: u32 = 10;
const SVGA_REG_BLUE_MASK: u32 = 11;
const SVGA_REG_FB_START: u32 = 13;
const SVGA_REG_FB_OFFSET: u32 = 14;
const SVGA_REG_CAPABILITIES: u32 = 17;
const SVGA_REG_MEM_START: u32 = 18;
const SVGA_REG_MEM_SIZE: u32 = 19;
const SVGA_REG_CONFIG_DONE: u32 = 20;
const SVGA_REG_SYNC: u32 = 21;
const SVGA_REG_BUSY: u32 = 22;

const SVGA_CAP_RECT_FILL: u32 = 1 << 0;
const SVGA_FIFO_MIN: usize = 0;
const SVGA_FIFO_MAX: usize = 1;
const SVGA_FIFO_NEXT: usize = 2;
const SVGA_FIFO_STOP: usize = 3;
const SVGA_FIFO_LEGACY_MIN: u32 = 16;
const SVGA_CMD_RECT_FILL: u32 = 2;
const FIFO_MINIMUM_COMMAND_BYTES: u32 = 10 * 1024;
const POLL_LIMIT: usize = 20_000_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SvgaError {
    MissingIoBar,
    MissingFramebufferBar,
    MissingFifoBar,
    UnsupportedVersion,
    UnsupportedMode,
    InvalidFifo,
    MapFailed,
    Timeout,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct SvgaStats {
    pub ready: bool,
    pub faulted: bool,
    pub commands: u64,
    pub pixels: u64,
    pub completed_batches: u64,
}

struct SvgaDevice {
    _function: PciFunction,
    io_base: u16,
    fifo: *mut u32,
    fifo_bytes: u32,
    width: u32,
    height: u32,
    faulted: bool,
    commands: u64,
    pixels: u64,
    completed_batches: u64,
}

unsafe impl Send for SvgaDevice {}

static DEVICE: IrqSafeSpinlock<Option<SvgaDevice>> = IrqSafeSpinlock::new(None);

/// Activates accelerated commands only when the primary firmware framebuffer
/// is the SVGA device's own BAR. A secondary adapter must never be allowed to
/// render into an unrelated scanout merely because its PCI ID is familiar.
pub unsafe fn probe(
    width: u32,
    height: u32,
    framebuffer_address: u64,
) -> Result<bool, SvgaError> {
    if DEVICE.lock().is_some() {
        return Ok(true);
    }
    let Some(function) = pci::find_vendor_device(VMWARE_VENDOR_ID, VMWARE_SVGA_II_DEVICE_ID) else {
        return Ok(false);
    };
    let io = function.io_bar(0).ok_or(SvgaError::MissingIoBar)?;
    let framebuffer = function
        .memory_bar(1)
        .ok_or(SvgaError::MissingFramebufferBar)?;
    let fifo_bar = function
        .memory_bar(2)
        .ok_or(SvgaError::MissingFifoBar)?;
    if io.size < 8 || width == 0 || height == 0 {
        return Err(SvgaError::UnsupportedMode);
    }
    function.enable_io_and_memory_space();

    write_register(io.base_port, SVGA_REG_ID, SVGA_ID_2);
    if read_register(io.base_port, SVGA_REG_ID) != SVGA_ID_2 {
        return Err(SvgaError::UnsupportedVersion);
    }
    let capabilities = read_register(io.base_port, SVGA_REG_CAPABILITIES);
    if capabilities & SVGA_CAP_RECT_FILL == 0 {
        return Err(SvgaError::UnsupportedVersion);
    }
    let fifo_start = read_register(io.base_port, SVGA_REG_MEM_START) as u64;
    let fifo_bytes = read_register(io.base_port, SVGA_REG_MEM_SIZE);
    let inherited_width = read_register(io.base_port, SVGA_REG_WIDTH);
    let inherited_height = read_register(io.base_port, SVGA_REG_HEIGHT);
    if fifo_start != fifo_bar.physical_address
        || fifo_bytes as u64 > fifo_bar.size
        || fifo_bytes < SVGA_FIFO_LEGACY_MIN + FIFO_MINIMUM_COMMAND_BYTES
        || fifo_bytes & 3 != 0
    {
        return Err(SvgaError::InvalidFifo);
    }
    let fifo = memory::vmm::map_mmio(fifo_start, fifo_bytes as usize)
        .map_err(|_| SvgaError::MapFailed)? as *mut u32;

    // Establish a deterministic 32-bit mode before matching the scanout BAR.
    write_register(io.base_port, SVGA_REG_ENABLE, 0);
    write_register(io.base_port, SVGA_REG_WIDTH, width);
    write_register(io.base_port, SVGA_REG_HEIGHT, height);
    write_register(io.base_port, SVGA_REG_BITS_PER_PIXEL, 32);
    write_register(io.base_port, SVGA_REG_ENABLE, 1);
    if read_register(io.base_port, SVGA_REG_WIDTH) != width
        || read_register(io.base_port, SVGA_REG_HEIGHT) != height
        || read_register(io.base_port, SVGA_REG_BITS_PER_PIXEL) != 32
        || read_register(io.base_port, SVGA_REG_RED_MASK) != 0x00ff_0000
        || read_register(io.base_port, SVGA_REG_GREEN_MASK) != 0x0000_ff00
        || read_register(io.base_port, SVGA_REG_BLUE_MASK) != 0x0000_00ff
    {
        return Err(SvgaError::UnsupportedMode);
    }
    let scanout_address = (read_register(io.base_port, SVGA_REG_FB_START) as u64)
        .checked_add(read_register(io.base_port, SVGA_REG_FB_OFFSET) as u64)
        .ok_or(SvgaError::UnsupportedMode)?;
    if scanout_address != framebuffer.physical_address
        || framebuffer_address != scanout_address
    {
        return Err(SvgaError::UnsupportedMode);
    }

    write_register(io.base_port, SVGA_REG_CONFIG_DONE, 0);
    write_volatile(fifo.add(SVGA_FIFO_MIN), SVGA_FIFO_LEGACY_MIN);
    write_volatile(fifo.add(SVGA_FIFO_MAX), fifo_bytes);
    write_volatile(fifo.add(SVGA_FIFO_NEXT), SVGA_FIFO_LEGACY_MIN);
    write_volatile(fifo.add(SVGA_FIFO_STOP), SVGA_FIFO_LEGACY_MIN);
    fence(Ordering::Release);
    write_register(io.base_port, SVGA_REG_CONFIG_DONE, 1);
    if read_register(io.base_port, SVGA_REG_CONFIG_DONE) == 0 {
        return Err(SvgaError::InvalidFifo);
    }

    *DEVICE.lock() = Some(SvgaDevice {
        _function: function,
        io_base: io.base_port,
        fifo,
        fifo_bytes,
        width,
        height,
        faulted: false,
        commands: 0,
        pixels: 0,
        completed_batches: 0,
    });
    crate::serial_log!(
        "svga: native 2D FIFO ready {}x{} inherited={}x{} fifo={}KiB cap=rect-fill",
        width,
        height,
        inherited_width,
        inherited_height,
        fifo_bytes / 1024
    );
    Ok(true)
}

/// Executes one clipped fill and waits for device completion. The explicit
/// completion preserves display-list ordering when a later command falls back
/// to CPU glyph rasterization.
pub fn fill_rect(x: u32, y: u32, width: u32, height: u32, color: u32) -> bool {
    let mut slot = DEVICE.lock();
    let Some(device) = slot.as_mut() else {
        return false;
    };
    if device.faulted
        || width == 0
        || height == 0
        || x.checked_add(width).is_none_or(|right| right > device.width)
        || y.checked_add(height).is_none_or(|bottom| bottom > device.height)
    {
        return false;
    }
    let words = [SVGA_CMD_RECT_FILL, color, x, y, width, height];
    if unsafe { device.push_words(&words).and_then(|_| device.synchronize()) }.is_err() {
        device.faulted = true;
        return false;
    }
    device.commands = device.commands.saturating_add(1);
    device.pixels = device
        .pixels
        .saturating_add(width as u64 * height as u64);
    true
}

pub fn stats() -> SvgaStats {
    match DEVICE.lock().as_ref() {
        Some(device) => SvgaStats {
            ready: true,
            faulted: device.faulted,
            commands: device.commands,
            pixels: device.pixels,
            completed_batches: device.completed_batches,
        },
        None => SvgaStats::default(),
    }
}

pub fn ready() -> bool {
    DEVICE
        .lock()
        .as_ref()
        .is_some_and(|device| !device.faulted)
}

/// QEMU and physical SVGA implementations may publish the new register mode
/// before the scanout engine has observed it. Yield across several timer
/// interrupts once during boot so no command is issued against stale bounds.
pub fn settle_mode() {
    if !ready() {
        return;
    }
    let deadline = crate::interrupts::get_system_ticks().saturating_add(5);
    while crate::interrupts::get_system_ticks() < deadline {
        unsafe {
            asm!("sti", "hlt", options(nomem, nostack));
        }
    }
}

impl SvgaDevice {
    unsafe fn push_words(&mut self, words: &[u32]) -> Result<(), SvgaError> {
        let bytes = (words.len() as u32)
            .checked_mul(4)
            .ok_or(SvgaError::InvalidFifo)?;
        if bytes + 4 > self.fifo_bytes - SVGA_FIFO_LEGACY_MIN {
            return Err(SvgaError::InvalidFifo);
        }
        let mut next = read_volatile(self.fifo.add(SVGA_FIFO_NEXT));
        let mut stop = read_volatile(self.fifo.add(SVGA_FIFO_STOP));
        if !self.valid_offsets(next, stop) {
            return Err(SvgaError::InvalidFifo);
        }
        if self.free_bytes(next, stop) < bytes {
            self.synchronize()?;
            next = read_volatile(self.fifo.add(SVGA_FIFO_NEXT));
            stop = read_volatile(self.fifo.add(SVGA_FIFO_STOP));
            if !self.valid_offsets(next, stop) || self.free_bytes(next, stop) < bytes {
                return Err(SvgaError::InvalidFifo);
            }
        }
        for &word in words {
            write_volatile(self.fifo.add((next / 4) as usize), word);
            next += 4;
            if next == self.fifo_bytes {
                next = SVGA_FIFO_LEGACY_MIN;
            }
        }
        fence(Ordering::Release);
        write_volatile(self.fifo.add(SVGA_FIFO_NEXT), next);
        Ok(())
    }

    unsafe fn synchronize(&mut self) -> Result<(), SvgaError> {
        write_register(self.io_base, SVGA_REG_SYNC, 1);
        for _ in 0..POLL_LIMIT {
            if read_register(self.io_base, SVGA_REG_BUSY) == 0 {
                fence(Ordering::Acquire);
                self.completed_batches = self.completed_batches.saturating_add(1);
                return Ok(());
            }
            core::hint::spin_loop();
        }
        Err(SvgaError::Timeout)
    }

    unsafe fn valid_offsets(&self, next: u32, stop: u32) -> bool {
        next >= SVGA_FIFO_LEGACY_MIN
            && next < self.fifo_bytes
            && stop >= SVGA_FIFO_LEGACY_MIN
            && stop < self.fifo_bytes
            && next & 3 == 0
            && stop & 3 == 0
    }

    fn free_bytes(&self, next: u32, stop: u32) -> u32 {
        if next >= stop {
            (self.fifo_bytes - next) + (stop - SVGA_FIFO_LEGACY_MIN) - 4
        } else {
            stop - next - 4
        }
    }
}

unsafe fn write_register(base: u16, index: u32, value: u32) {
    outl(base + SVGA_INDEX_PORT, index);
    outl(base + SVGA_VALUE_PORT, value);
}

unsafe fn read_register(base: u16, index: u32) -> u32 {
    outl(base + SVGA_INDEX_PORT, index);
    inl(base + SVGA_VALUE_PORT)
}

unsafe fn outl(port: u16, value: u32) {
    asm!(
        "out dx, eax",
        in("dx") port,
        in("eax") value,
        options(nomem, nostack, preserves_flags)
    );
}

unsafe fn inl(port: u16) -> u32 {
    let value: u32;
    asm!(
        "in eax, dx",
        in("dx") port,
        out("eax") value,
        options(nomem, nostack, preserves_flags)
    );
    value
}

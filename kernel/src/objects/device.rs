// src/objects/device.rs

use crate::objects::{AuthorityRecord, EmuruObject};
use core::arch::asm;
use core::ptr;

// ============================================================================
// Constants & Type IDs
// ============================================================================

/// Unique compile-time Type ID for legacy I/O Port devices.
pub const TYPE_ID_IO_PORT: u16 = 0x0100;

/// Unique compile-time Type ID for Memory-Mapped I/O (MMIO) devices.
pub const TYPE_ID_MMIO: u16 = 0x0101;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum DeviceState {
    Active = 1,
    Quiesced = 2,
    Faulted = 3,
    Removed = 4,
}

// ============================================================================
// I/O Port Device Object (x86 Legacy / PIC / PIT)
// ============================================================================

/// Represents a hardware device accessed via x86 `in` and `out` instructions.
/// Provides strictly typed, bounds-checked access to a contiguous range of ports.
pub struct IoPortDevice {
    base_port: u16,
    port_count: u16,
    owner_driver: u64,
    state: DeviceState,
    authority: Option<AuthorityRecord>,
}

impl core::fmt::Debug for IoPortDevice {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("IoPortDevice")
            .field("base_port", &self.base_port)
            .field("port_count", &self.port_count)
            .field("owner_driver", &self.owner_driver)
            .field("state", &self.state)
            .finish()
    }
}

impl IoPortDevice {
    /// Initializes a new I/O Port Device object.
    #[inline(always)]
    pub const fn new(base_port: u16, port_count: u16) -> Self {
        Self {
            base_port,
            port_count,
            owner_driver: 0,
            state: DeviceState::Active,
            authority: None,
        }
    }

    pub fn bind(
        &mut self,
        owner_driver: u64,
        authority: AuthorityRecord,
    ) -> Option<&AuthorityRecord> {
        if owner_driver == 0 || self.authority.is_some() {
            return None;
        }
        self.owner_driver = owner_driver;
        self.authority = Some(authority);
        self.authority.as_ref()
    }

    pub const fn state(&self) -> DeviceState {
        self.state
    }
    pub const fn owner_driver(&self) -> u64 {
        self.owner_driver
    }
    pub fn quiesce(&mut self) -> bool {
        if self.state != DeviceState::Active {
            return false;
        }
        self.state = DeviceState::Quiesced;
        true
    }
    pub fn resume(&mut self) -> bool {
        if self.state != DeviceState::Quiesced {
            return false;
        }
        self.state = DeviceState::Active;
        true
    }
    pub fn fault(&mut self) {
        if self.state != DeviceState::Removed {
            self.state = DeviceState::Faulted;
        }
    }
    pub fn remove(&mut self) {
        self.state = DeviceState::Removed;
        if let Some(authority) = self.authority.as_ref() {
            authority.retire();
        }
    }

    #[inline(always)]
    pub fn contains(&self, offset: u16, width: u16) -> bool {
        self.state == DeviceState::Active
            && width != 0
            && offset <= self.port_count.saturating_sub(width)
    }

    #[inline(always)]
    pub fn read_u8_checked(&self, offset: u16) -> Option<u8> {
        self.contains(offset, 1).then(|| self.read_u8(offset))
    }

    #[inline(always)]
    pub fn write_u8_checked(&self, offset: u16, value: u8) -> bool {
        if !self.contains(offset, 1) {
            return false;
        }
        self.write_u8(offset, value);
        true
    }

    /// Writes a byte to the specified port offset.
    #[inline(always)]
    pub fn write_u8(&self, offset: u16, value: u8) {
        if self.state == DeviceState::Active && offset < self.port_count {
            unsafe {
                asm!(
                    "out dx, al",
                    in("dx") self.base_port + offset,
                    in("al") value,
                    options(nomem, nostack, preserves_flags)
                );
            }
        }
    }

    /// Reads a byte from the specified port offset.
    #[inline(always)]
    pub fn read_u8(&self, offset: u16) -> u8 {
        if self.state != DeviceState::Active || offset >= self.port_count {
            return 0xFF; // Standard hardware floating bus response
        }
        let value: u8;
        unsafe {
            asm!(
                "in al, dx",
                out("al") value,
                in("dx") self.base_port + offset,
                options(nomem, nostack, preserves_flags)
            );
        }
        value
    }

    /// Writes a 32-bit word to the specified port offset.
    #[inline(always)]
    pub fn write_u32(&self, offset: u16, value: u32) {
        if self.state == DeviceState::Active && self.contains(offset, 4) {
            unsafe {
                asm!(
                    "out dx, eax",
                    in("dx") self.base_port + offset,
                    in("eax") value,
                    options(nomem, nostack, preserves_flags)
                );
            }
        }
    }

    /// Reads a 32-bit word from the specified port offset.
    #[inline(always)]
    pub fn read_u32(&self, offset: u16) -> u32 {
        if self.state != DeviceState::Active || !self.contains(offset, 4) {
            return 0xFFFF_FFFF;
        }
        let value: u32;
        unsafe {
            asm!(
                "in eax, dx",
                out("eax") value,
                in("dx") self.base_port + offset,
                options(nomem, nostack, preserves_flags)
            );
        }
        value
    }
}

impl EmuruObject for IoPortDevice {
    const TYPE_ID: u16 = TYPE_ID_IO_PORT;

    /// Disables the device object, preventing further hardware manipulation.
    fn destroy(&mut self) {
        self.remove();
        self.base_port = 0;
        self.port_count = 0;
    }
}

// ============================================================================
// MMIO Device Object (PCIe / Local APIC / Framebuffer)
// ============================================================================

/// Represents a hardware device accessed via memory-mapped physical addresses.
/// Bound directly to the Virtual Memory Manager (VMM) via the Higher Half Direct Map (HHDM).
pub struct MmioDevice {
    /// The virtual address mapping to the physical device memory.
    base_address: *mut u8,
    /// Total mapped size in bytes.
    size: usize,
    /// Hardware IRQ line associated with this device, if any.
    irq: Option<u8>,
    owner_driver: u64,
    state: DeviceState,
    authority: Option<AuthorityRecord>,
}

impl core::fmt::Debug for MmioDevice {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("MmioDevice")
            .field("base_address", &self.base_address)
            .field("size", &self.size)
            .field("irq", &self.irq)
            .field("owner_driver", &self.owner_driver)
            .field("state", &self.state)
            .finish()
    }
}

// Ensure the struct can be safely sent across kernel execution contexts.
unsafe impl Send for MmioDevice {}
unsafe impl Sync for MmioDevice {}

impl MmioDevice {
    /// Initializes a new MMIO Device object.
    /// Caller must guarantee `base_address` is validly mapped in the VMM
    /// with strict Uncacheable (UC) memory semantics.
    #[inline(always)]
    pub const fn new(base_address: *mut u8, size: usize, irq: Option<u8>) -> Self {
        Self {
            base_address,
            size,
            irq,
            owner_driver: 0,
            state: DeviceState::Active,
            authority: None,
        }
    }

    pub fn bind(
        &mut self,
        owner_driver: u64,
        authority: AuthorityRecord,
    ) -> Option<&AuthorityRecord> {
        if owner_driver == 0 || self.authority.is_some() {
            return None;
        }
        self.owner_driver = owner_driver;
        self.authority = Some(authority);
        self.authority.as_ref()
    }

    pub const fn state(&self) -> DeviceState {
        self.state
    }
    pub const fn owner_driver(&self) -> u64 {
        self.owner_driver
    }
    pub fn quiesce(&mut self) -> bool {
        if self.state != DeviceState::Active {
            return false;
        }
        self.state = DeviceState::Quiesced;
        true
    }
    pub fn resume(&mut self) -> bool {
        if self.state != DeviceState::Quiesced {
            return false;
        }
        self.state = DeviceState::Active;
        true
    }
    pub fn fault(&mut self) {
        if self.state != DeviceState::Removed {
            self.state = DeviceState::Faulted;
        }
    }
    pub fn remove(&mut self) {
        self.state = DeviceState::Removed;
        if let Some(authority) = self.authority.as_ref() {
            authority.retire();
        }
    }

    #[inline(always)]
    pub fn contains(&self, offset: usize, width: usize) -> bool {
        self.state == DeviceState::Active && width != 0 && offset <= self.size.saturating_sub(width)
    }

    #[inline(always)]
    pub fn read_u32_checked(&self, offset: usize) -> Option<u32> {
        self.contains(offset, 4).then(|| self.read_u32(offset))
    }

    #[inline(always)]
    pub fn write_u32_checked(&self, offset: usize, value: u32) -> bool {
        if !self.contains(offset, 4) {
            return false;
        }
        self.write_u32(offset, value);
        true
    }

    /// Writes a 32-bit value to a specific offset in device memory.
    #[inline(always)]
    pub fn write_u32(&self, offset: usize, value: u32) {
        if self.contains(offset, 4) {
            unsafe {
                let ptr = self.base_address.add(offset) as *mut u32;
                ptr::write_volatile(ptr, value);
            }
        }
    }

    /// Reads a 32-bit value from a specific offset in device memory.
    #[inline(always)]
    pub fn read_u32(&self, offset: usize) -> u32 {
        if !self.contains(offset, 4) {
            return 0xFFFF_FFFF;
        }
        unsafe {
            let ptr = self.base_address.add(offset) as *const u32;
            ptr::read_volatile(ptr)
        }
    }

    /// Writes a 64-bit value to a specific offset in device memory.
    #[inline(always)]
    pub fn write_u64(&self, offset: usize, value: u64) {
        if self.contains(offset, 8) {
            unsafe {
                let ptr = self.base_address.add(offset) as *mut u64;
                ptr::write_volatile(ptr, value);
            }
        }
    }

    /// Reads a 64-bit value from a specific offset in device memory.
    #[inline(always)]
    pub fn read_u64(&self, offset: usize) -> u64 {
        if !self.contains(offset, 8) {
            return 0xFFFF_FFFF_FFFF_FFFF;
        }
        unsafe {
            let ptr = self.base_address.add(offset) as *const u64;
            ptr::read_volatile(ptr)
        }
    }

    /// Returns the hardware IRQ associated with this device for the interrupt pipeline.
    #[inline(always)]
    pub const fn irq(&self) -> Option<u8> {
        self.irq
    }
}

impl EmuruObject for MmioDevice {
    const TYPE_ID: u16 = TYPE_ID_MMIO;

    /// Disables access to the MMIO device.
    /// Note: In a full integration, this is where you would signal the VMM
    /// to unmap the physical frames backing this device.
    fn destroy(&mut self) {
        self.remove();
        self.base_address = core::ptr::null_mut();
        self.size = 0;
        self.irq = None;
    }
}

//! Capability-checked Driver Kit ABI.
//!
//! A WASM driver can only call `submit(pointer)`. The pointer names a fixed
//! request descriptor inside that driver's private linear memory. No kernel or
//! device address is ever exposed to the module.

use crate::objects::{
    AccessRequest, CapabilitySpace, CapabilityToken, DmaAccessError, DmaDirection, PrincipalId,
    Rights, TYPE_ID_CONSOLE, TYPE_ID_DMA_BUFFER, TYPE_ID_DMA_DOMAIN, TYPE_ID_INTERRUPT,
    TYPE_ID_IO_PORT, TYPE_ID_MMIO, TYPE_ID_SYSTEM_CLOCK,
};

pub const REQUEST_VERSION: u16 = 1;
pub const REQUEST_SIZE: usize = 48;
pub const MAX_LOG_BYTES: usize = 512;

pub const OPCODE_LOG: u16 = 1;
pub const OPCODE_PORT_READ8: u16 = 2;
pub const OPCODE_PORT_WRITE8: u16 = 3;
pub const OPCODE_MMIO_READ32: u16 = 4;
pub const OPCODE_MMIO_WRITE32: u16 = 5;
pub const OPCODE_DMA_ALLOC: u16 = 6;
pub const OPCODE_DMA_WRITE: u16 = 7;
pub const OPCODE_DMA_READ: u16 = 8;
pub const OPCODE_DMA_INFO: u16 = 9;
pub const OPCODE_DMA_SYNC_DEVICE: u16 = 10;
pub const OPCODE_DMA_SYNC_CPU: u16 = 11;
pub const OPCODE_DMA_RELEASE: u16 = 12;
pub const OPCODE_IRQ_POLL: u16 = 13;
pub const OPCODE_IRQ_MASK: u16 = 14;
pub const OPCODE_IRQ_UNMASK: u16 = 15;
pub const OPCODE_IRQ_RELEASE: u16 = 16;
pub const OPCODE_DMA_DOMAIN_RELEASE: u16 = 17;
/// value = seconds since the Unix epoch (UTC). Needs a system-clock capability.
pub const OPCODE_CLOCK_SET: u16 = 18;

pub const OP_CONSOLE_WRITE: u8 = 1;
pub const OP_DEVICE_READ: u8 = 2;
pub const OP_DEVICE_WRITE: u8 = 3;
pub const OP_DMA_ALLOC: u8 = 4;
pub const OP_DMA_READ: u8 = 5;
pub const OP_DMA_WRITE: u8 = 6;
pub const OP_DMA_SYNC: u8 = 7;
pub const OP_DMA_RELEASE: u8 = 8;
pub const OP_IRQ_POLL: u8 = 9;
pub const OP_IRQ_CONTROL: u8 = 10;
pub const OP_IRQ_RELEASE: u8 = 11;
pub const OP_CLOCK_SET: u8 = 12;

pub const RIGHT_CONSOLE_WRITE: u64 = 1 << 0;
pub const RIGHT_DEVICE_READ: u64 = 1 << 1;
pub const RIGHT_DEVICE_WRITE: u64 = 1 << 2;
pub const RIGHT_DMA_ALLOC: u64 = 1 << 3;
pub const RIGHT_DMA_READ: u64 = 1 << 4;
pub const RIGHT_DMA_WRITE: u64 = 1 << 5;
pub const RIGHT_DMA_SYNC: u64 = 1 << 6;
pub const RIGHT_DMA_RELEASE: u64 = 1 << 7;
pub const RIGHT_IRQ_POLL: u64 = 1 << 8;
pub const RIGHT_IRQ_CONTROL: u64 = 1 << 9;
pub const RIGHT_IRQ_RELEASE: u64 = 1 << 10;
pub const RIGHT_CLOCK_SET: u64 = 1 << 11;

pub const STATUS_OK: i32 = 0;
pub const STATUS_BAD_REQUEST: i32 = -22;
pub const STATUS_DENIED: i32 = -13;
pub const STATUS_BAD_ADDRESS: i32 = -14;
pub const STATUS_WRONG_OBJECT: i32 = -88;
pub const STATUS_DEVICE_RANGE: i32 = -34;
pub const STATUS_BUSY: i32 = -16;
pub const STATUS_NO_MEMORY: i32 = -12;
pub const STATUS_QUOTA: i32 = -122;
pub const STATUS_NOT_SUPPORTED: i32 = -95;
pub const STATUS_IO: i32 = -5;

#[derive(Debug, Clone, Copy)]
struct Request {
    opcode: u16,
    expected_type: u16,
    operation: u8,
    length: u32,
    token: CapabilityToken,
    rights: Rights,
    address: u64,
    value: u64,
}

fn range(memory: &[u8], address: u64, length: usize) -> Option<core::ops::Range<usize>> {
    let start = usize::try_from(address).ok()?;
    let end = start.checked_add(length)?;
    (end <= memory.len()).then_some(start..end)
}

fn read_u16(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap())
}
fn read_u32(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}
fn read_u64(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}

fn decode(memory: &[u8], pointer: u32) -> Result<Request, i32> {
    let request_range = range(memory, pointer as u64, REQUEST_SIZE).ok_or(STATUS_BAD_ADDRESS)?;
    let bytes = &memory[request_range];
    if read_u16(bytes, 0) != REQUEST_VERSION || read_u16(bytes, 6) != 0 {
        return Err(STATUS_BAD_REQUEST);
    }
    let operation = read_u32(bytes, 8);
    if operation > u8::MAX as u32 {
        return Err(STATUS_BAD_REQUEST);
    }
    let token = CapabilityToken::from_raw(read_u64(bytes, 16)).ok_or(STATUS_DENIED)?;
    let rights_raw = read_u64(bytes, 24);
    if rights_raw == 0 {
        return Err(STATUS_BAD_REQUEST);
    }
    Ok(Request {
        opcode: read_u16(bytes, 2),
        expected_type: read_u16(bytes, 4),
        operation: operation as u8,
        length: read_u32(bytes, 12),
        token,
        rights: Rights::from_bits(rights_raw),
        address: read_u64(bytes, 32),
        value: read_u64(bytes, 40),
    })
}

fn authorize(
    capabilities: &CapabilitySpace<'static>,
    principal: PrincipalId,
    driver_id: u64,
    request: Request,
    expected_type: u16,
    operation: u8,
    rights: u64,
) -> Result<crate::objects::EmuruHandle, i32> {
    if request.expected_type != expected_type {
        return Err(STATUS_WRONG_OBJECT);
    }
    if request.operation != operation || request.rights.bits() != rights {
        return Err(STATUS_DENIED);
    }
    capabilities
        .authorize(AccessRequest {
            token: request.token,
            subject: principal,
            required_rights: request.rights,
            expected_object_type: request.expected_type,
            context: driver_id,
        })
        .map(|grant| grant.object)
        .map_err(|denial| match denial {
            crate::objects::AccessDenial::WrongObjectType => STATUS_WRONG_OBJECT,
            _ => STATUS_DENIED,
        })
}

pub fn submit(
    memory: &mut [u8],
    pointer: u32,
    capabilities: &CapabilitySpace<'static>,
    principal: PrincipalId,
    driver_id: u64,
) -> i32 {
    let request = match decode(memory, pointer) {
        Ok(request) => request,
        Err(status) => return status,
    };
    match request.opcode {
        OPCODE_LOG => {
            if request.length == 0 || request.length as usize > MAX_LOG_BYTES || request.value != 0
            {
                return STATUS_BAD_REQUEST;
            }
            if let Err(status) = authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_CONSOLE,
                OP_CONSOLE_WRITE,
                RIGHT_CONSOLE_WRITE,
            ) {
                return status;
            }
            let Some(message_range) = range(memory, request.address, request.length as usize)
            else {
                return STATUS_BAD_ADDRESS;
            };
            let Ok(message) = core::str::from_utf8(&memory[message_range]) else {
                return STATUS_BAD_REQUEST;
            };
            crate::interrupts::write_console(message);
            request.length as i32
        }
        OPCODE_PORT_READ8 => {
            if request.length != 1 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_IO_PORT,
                OP_DEVICE_READ,
                RIGHT_DEVICE_READ,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let Some(output) = range(memory, request.value, 1) else {
                return STATUS_BAD_ADDRESS;
            };
            match crate::driver::read_port_u8(object, request.address) {
                Some(value) => {
                    memory[output.start] = value;
                    STATUS_OK
                }
                None => STATUS_DEVICE_RANGE,
            }
        }
        OPCODE_PORT_WRITE8 => {
            if request.length != 1 || request.value > u8::MAX as u64 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_IO_PORT,
                OP_DEVICE_WRITE,
                RIGHT_DEVICE_WRITE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            if crate::driver::write_port_u8(object, request.address, request.value as u8) {
                STATUS_OK
            } else {
                STATUS_DEVICE_RANGE
            }
        }
        OPCODE_MMIO_READ32 => {
            if request.length != 4 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_MMIO,
                OP_DEVICE_READ,
                RIGHT_DEVICE_READ,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let Some(output) = range(memory, request.value, 4) else {
                return STATUS_BAD_ADDRESS;
            };
            match crate::driver::read_mmio_u32(object, request.address) {
                Some(value) => {
                    memory[output].copy_from_slice(&value.to_le_bytes());
                    STATUS_OK
                }
                None => STATUS_DEVICE_RANGE,
            }
        }
        OPCODE_MMIO_WRITE32 => {
            if request.length != 4 || request.value > u32::MAX as u64 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_MMIO,
                OP_DEVICE_WRITE,
                RIGHT_DEVICE_WRITE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            if crate::driver::write_mmio_u32(object, request.address, request.value as u32) {
                STATUS_OK
            } else {
                STATUS_DEVICE_RANGE
            }
        }
        OPCODE_DMA_ALLOC => {
            let direction = match DmaDirection::from_raw(request.value) {
                Some(direction) => direction,
                None => return STATUS_BAD_REQUEST,
            };
            let output = match range(memory, request.address, 24) {
                Some(output) => output,
                None => return STATUS_BAD_ADDRESS,
            };
            let domain = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_DOMAIN,
                OP_DMA_ALLOC,
                RIGHT_DMA_ALLOC,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let grant = match unsafe {
                crate::driver::dma::allocate_buffer(
                    domain,
                    capabilities,
                    principal,
                    driver_id,
                    request.length as usize,
                    direction,
                    Rights::from_bits(
                        RIGHT_DMA_SYNC
                            | RIGHT_DMA_RELEASE
                            | if direction.permits_cpu_read() {
                                RIGHT_DMA_READ
                            } else {
                                0
                            }
                            | if direction.permits_cpu_write() {
                                RIGHT_DMA_WRITE
                            } else {
                                0
                            },
                    ),
                )
            } {
                Ok(grant) => grant,
                Err(crate::driver::DriverError::QuotaExceeded) => return STATUS_QUOTA,
                Err(crate::driver::DriverError::OutOfMemory) => return STATUS_NO_MEMORY,
                Err(crate::driver::DriverError::IommuUnavailable) => return STATUS_NOT_SUPPORTED,
                Err(_) => return STATUS_IO,
            };
            let output = &mut memory[output];
            output[0..8].copy_from_slice(&grant.capability.raw().to_le_bytes());
            output[8..16].copy_from_slice(&grant.device_address.to_le_bytes());
            output[16..24].copy_from_slice(&(grant.length as u64).to_le_bytes());
            STATUS_OK
        }
        OPCODE_DMA_WRITE => {
            if request.length == 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_BUFFER,
                OP_DMA_WRITE,
                RIGHT_DMA_WRITE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let source = match range(memory, request.value, request.length as usize) {
                Some(source) => source,
                None => return STATUS_BAD_ADDRESS,
            };
            match crate::driver::dma::write(object, request.address, &memory[source]) {
                Ok(()) => STATUS_OK,
                Err(DmaAccessError::OutOfRange) => STATUS_DEVICE_RANGE,
                Err(DmaAccessError::DeviceOwned) => STATUS_BUSY,
                Err(_) => STATUS_DENIED,
            }
        }
        OPCODE_DMA_READ => {
            if request.length == 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_BUFFER,
                OP_DMA_READ,
                RIGHT_DMA_READ,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let destination = match range(memory, request.value, request.length as usize) {
                Some(destination) => destination,
                None => return STATUS_BAD_ADDRESS,
            };
            match crate::driver::dma::read(object, request.address, &mut memory[destination]) {
                Ok(()) => STATUS_OK,
                Err(DmaAccessError::OutOfRange) => STATUS_DEVICE_RANGE,
                Err(DmaAccessError::DeviceOwned) => STATUS_BUSY,
                Err(_) => STATUS_DENIED,
            }
        }
        OPCODE_DMA_INFO => {
            if request.length != 24 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_BUFFER,
                OP_DMA_READ,
                RIGHT_DMA_READ,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let output = match range(memory, request.address, 24) {
                Some(output) => output,
                None => return STATUS_BAD_ADDRESS,
            };
            let Some((device_address, length, direction)) = crate::driver::dma::info(object) else {
                return STATUS_IO;
            };
            let output = &mut memory[output];
            output[0..8].copy_from_slice(&device_address.to_le_bytes());
            output[8..16].copy_from_slice(&(length as u64).to_le_bytes());
            output[16..24].copy_from_slice(&(direction as u64).to_le_bytes());
            STATUS_OK
        }
        OPCODE_DMA_SYNC_DEVICE | OPCODE_DMA_SYNC_CPU => {
            if request.length != 0 || request.address != 0 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_BUFFER,
                OP_DMA_SYNC,
                RIGHT_DMA_SYNC,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let success = if request.opcode == OPCODE_DMA_SYNC_DEVICE {
                crate::driver::dma::sync_for_device(object)
            } else {
                crate::driver::dma::sync_for_cpu(object)
            };
            if success {
                STATUS_OK
            } else {
                STATUS_BUSY
            }
        }
        OPCODE_DMA_RELEASE => {
            if request.length != 0 || request.address != 0 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_BUFFER,
                OP_DMA_RELEASE,
                RIGHT_DMA_RELEASE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            match crate::driver::dma::release_buffer(object, request.token, capabilities) {
                Ok(()) => STATUS_OK,
                Err(crate::driver::DriverError::DeviceBusy) => STATUS_BUSY,
                Err(_) => STATUS_IO,
            }
        }
        OPCODE_IRQ_POLL => {
            if request.length != 16 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_INTERRUPT,
                OP_IRQ_POLL,
                RIGHT_IRQ_POLL,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let output = match range(memory, request.address, 16) {
                Some(output) => output,
                None => return STATUS_BAD_ADDRESS,
            };
            let Some((pending, overflowed)) = crate::driver::irq::poll(object) else {
                return STATUS_IO;
            };
            let output = &mut memory[output];
            output[0..4].copy_from_slice(&pending.to_le_bytes());
            output[4..8].fill(0);
            output[8..16].copy_from_slice(&overflowed.to_le_bytes());
            STATUS_OK
        }
        OPCODE_IRQ_MASK | OPCODE_IRQ_UNMASK => {
            if request.length != 0 || request.address != 0 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_INTERRUPT,
                OP_IRQ_CONTROL,
                RIGHT_IRQ_CONTROL,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            let success = if request.opcode == OPCODE_IRQ_MASK {
                crate::driver::irq::mask(object)
            } else {
                crate::driver::irq::unmask(object)
            };
            if success {
                STATUS_OK
            } else {
                STATUS_IO
            }
        }
        OPCODE_IRQ_RELEASE => {
            if request.length != 0 || request.address != 0 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_INTERRUPT,
                OP_IRQ_RELEASE,
                RIGHT_IRQ_RELEASE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            match crate::driver::irq::remove(object, request.token, capabilities) {
                Ok(()) => STATUS_OK,
                Err(_) => STATUS_IO,
            }
        }
        OPCODE_DMA_DOMAIN_RELEASE => {
            if request.length != 0 || request.address != 0 || request.value != 0 {
                return STATUS_BAD_REQUEST;
            }
            let object = match authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_DMA_DOMAIN,
                OP_DMA_RELEASE,
                RIGHT_DMA_RELEASE,
            ) {
                Ok(object) => object,
                Err(status) => return status,
            };
            match crate::driver::dma::release_domain(object, request.token, capabilities) {
                Ok(()) => STATUS_OK,
                Err(crate::driver::DriverError::DeviceBusy) => STATUS_BUSY,
                Err(_) => STATUS_IO,
            }
        }
        OPCODE_CLOCK_SET => {
            if request.length != 0 || request.address != 0 {
                return STATUS_BAD_REQUEST;
            }
            if let Err(status) = authorize(
                capabilities,
                principal,
                driver_id,
                request,
                TYPE_ID_SYSTEM_CLOCK,
                OP_CLOCK_SET,
                RIGHT_CLOCK_SET,
            ) {
                return status;
            }
            if crate::platform::rtc::set_from_driver(request.value, driver_id) {
                STATUS_OK
            } else {
                STATUS_BAD_REQUEST
            }
        }
        _ => STATUS_BAD_REQUEST,
    }
}

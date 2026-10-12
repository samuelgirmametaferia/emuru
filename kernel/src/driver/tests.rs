use super::{kit, wasm, DriverError};
use crate::objects::{
    DeviceState, DriverState, Rights, TYPE_ID_CONSOLE, TYPE_ID_DMA_BUFFER, TYPE_ID_DMA_DOMAIN,
    TYPE_ID_INTERRUPT, TYPE_ID_MMIO,
};
use alloc::vec::Vec;

fn push_u32_leb(output: &mut Vec<u8>, mut value: u32) {
    loop {
        let mut byte = (value & 0x7f) as u8;
        value >>= 7;
        if value != 0 {
            byte |= 0x80;
        }
        output.push(byte);
        if value == 0 {
            break;
        }
    }
}

fn push_i32_leb(output: &mut Vec<u8>, mut value: i32) {
    loop {
        let byte = (value as u8) & 0x7f;
        value >>= 7;
        let done = (value == 0 && byte & 0x40 == 0) || (value == -1 && byte & 0x40 != 0);
        output.push(if done { byte } else { byte | 0x80 });
        if done {
            break;
        }
    }
}

fn section(module: &mut Vec<u8>, id: u8, payload: &[u8]) {
    module.push(id);
    push_u32_leb(module, payload.len() as u32);
    module.extend_from_slice(payload);
}

fn driver_module(body_code: &[u8], bounded_memory: bool) -> Vec<u8> {
    let mut module = b"\0asm\x01\0\0\0".to_vec();
    // (i32)->i32 for submit, ()->i32 for driver_main.
    section(
        &mut module,
        1,
        &[2, 0x60, 1, 0x7f, 1, 0x7f, 0x60, 0, 1, 0x7f],
    );

    let mut imports = Vec::new();
    imports.push(1);
    imports.push(12);
    imports.extend_from_slice(b"emuru.driver");
    imports.push(6);
    imports.extend_from_slice(b"submit");
    imports.extend_from_slice(&[0, 0]); // function import, type 0
    section(&mut module, 2, &imports);
    section(&mut module, 3, &[1, 1]); // one defined function, type 1
    if bounded_memory {
        section(&mut module, 5, &[1, 1, 1, 1]); // one memory, min=1 max=1
    } else {
        section(&mut module, 5, &[1, 0, 1]); // deliberately missing maximum
    }

    let mut exports = Vec::new();
    exports.extend_from_slice(&[1, 11]);
    exports.extend_from_slice(b"driver_main");
    exports.extend_from_slice(&[0, 1]); // function index 1 (after import)
    section(&mut module, 7, &exports);

    let mut function_body = Vec::new();
    function_body.push(0); // no locals
    function_body.extend_from_slice(body_code);
    let mut code = Vec::new();
    code.push(1);
    push_u32_leb(&mut code, function_body.len() as u32);
    code.extend_from_slice(&function_body);
    section(&mut module, 10, &code);
    module
}

fn checked_submit_module() -> Vec<u8> {
    let mut body = Vec::new();
    // Prove the interpreted driver can modify only its linear memory.
    body.extend_from_slice(&[0x41]);
    push_i32_leb(&mut body, 256);
    body.extend_from_slice(&[0x41]);
    push_i32_leb(&mut body, 0x1234_5678);
    body.extend_from_slice(&[0x36, 2, 0]); // i32.store align=4 offset=0
    body.extend_from_slice(&[0x41, 0, 0x10, 0, 0x0b]); // submit(0); end
    driver_module(&body, true)
}

fn request(
    opcode: u16,
    expected_type: u16,
    operation: u8,
    length: u32,
    token: u64,
    rights: u64,
    address: u64,
    value: u64,
) -> [u8; kit::REQUEST_SIZE] {
    let mut bytes = [0u8; kit::REQUEST_SIZE];
    bytes[0..2].copy_from_slice(&kit::REQUEST_VERSION.to_le_bytes());
    bytes[2..4].copy_from_slice(&opcode.to_le_bytes());
    bytes[4..6].copy_from_slice(&expected_type.to_le_bytes());
    bytes[8..12].copy_from_slice(&(operation as u32).to_le_bytes());
    bytes[12..16].copy_from_slice(&length.to_le_bytes());
    bytes[16..24].copy_from_slice(&token.to_le_bytes());
    bytes[24..32].copy_from_slice(&rights.to_le_bytes());
    bytes[32..40].copy_from_slice(&address.to_le_bytes());
    bytes[40..48].copy_from_slice(&value.to_le_bytes());
    bytes
}

pub unsafe fn run() {
    let module = checked_submit_module();
    let created = super::create(&module, 1, 32).expect("driver kit: valid module rejected");
    let message = b"hello from an isolated Emuru WASM driver\n";
    super::write_local_memory(created.handle, 64, message).unwrap();
    let log = request(
        kit::OPCODE_LOG,
        TYPE_ID_CONSOLE,
        kit::OP_CONSOLE_WRITE,
        message.len() as u32,
        created.console.raw(),
        kit::RIGHT_CONSOLE_WRITE,
        64,
        0,
    );
    super::write_local_memory(created.handle, 0, &log).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        message.len() as i32
    );
    let mut marker = [0u8; 4];
    super::read_local_memory(created.handle, 256, &mut marker).unwrap();
    assert_eq!(u32::from_le_bytes(marker), 0x1234_5678);
    assert_eq!(super::state(created.handle), Some(DriverState::Ready));

    // A wrong expected object type is denied before the console capability is touched.
    let wrong_type = request(
        kit::OPCODE_LOG,
        TYPE_ID_MMIO,
        kit::OP_CONSOLE_WRITE,
        message.len() as u32,
        created.console.raw(),
        kit::RIGHT_CONSOLE_WRITE,
        64,
        0,
    );
    super::write_local_memory(created.handle, 0, &wrong_type).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        kit::STATUS_WRONG_OBJECT
    );

    // The descriptor is valid but its payload points outside private memory.
    let bad_pointer = request(
        kit::OPCODE_LOG,
        TYPE_ID_CONSOLE,
        kit::OP_CONSOLE_WRITE,
        16,
        created.console.raw(),
        kit::RIGHT_CONSOLE_WRITE,
        u64::MAX - 7,
        0,
    );
    super::write_local_memory(created.handle, 0, &bad_pointer).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        kit::STATUS_BAD_ADDRESS
    );
    assert_eq!(
        super::write_local_memory(created.handle, wasm::WASM_PAGE_SIZE - 2, &[1, 2, 3]),
        Err(DriverError::MemoryOutOfBounds),
    );

    // Exercise capability-checked MMIO against local fake hardware; the WASM
    // module receives neither this pointer nor any kernel virtual address.
    let mut fake_mmio = [0u32; 4];
    let mmio_grant = super::register_mmio_managed(
        created.handle,
        fake_mmio.as_mut_ptr() as *mut u8,
        core::mem::size_of_val(&fake_mmio),
        None,
        Rights::from_bits(kit::RIGHT_DEVICE_READ | kit::RIGHT_DEVICE_WRITE),
    )
    .unwrap();
    let mmio = mmio_grant.capability;
    let write = request(
        kit::OPCODE_MMIO_WRITE32,
        TYPE_ID_MMIO,
        kit::OP_DEVICE_WRITE,
        4,
        mmio.raw(),
        kit::RIGHT_DEVICE_WRITE,
        4,
        0xa5a5_1234,
    );
    super::write_local_memory(created.handle, 0, &write).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    assert_eq!(
        core::ptr::read_volatile(fake_mmio.as_ptr().add(1)),
        0xa5a5_1234
    );

    let read = request(
        kit::OPCODE_MMIO_READ32,
        TYPE_ID_MMIO,
        kit::OP_DEVICE_READ,
        4,
        mmio.raw(),
        kit::RIGHT_DEVICE_READ,
        4,
        320,
    );
    super::write_local_memory(created.handle, 0, &read).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    let mut result = [0u8; 4];
    super::read_local_memory(created.handle, 320, &mut result).unwrap();
    assert_eq!(u32::from_le_bytes(result), 0xa5a5_1234);

    let out_of_device = request(
        kit::OPCODE_MMIO_READ32,
        TYPE_ID_MMIO,
        kit::OP_DEVICE_READ,
        4,
        mmio.raw(),
        kit::RIGHT_DEVICE_READ,
        15,
        320,
    );
    super::write_local_memory(created.handle, 0, &out_of_device).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        kit::STATUS_DEVICE_RANGE
    );

    assert!(super::quiesce_mmio(mmio_grant.handle));
    assert_eq!(
        super::mmio_state(mmio_grant.handle),
        Some(DeviceState::Quiesced)
    );
    super::write_local_memory(created.handle, 0, &read).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        kit::STATUS_DEVICE_RANGE
    );
    assert!(super::resume_mmio(mmio_grant.handle));
    assert_eq!(
        super::mmio_state(mmio_grant.handle),
        Some(DeviceState::Active)
    );
    super::write_local_memory(created.handle, 0, &read).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    super::hot_remove_mmio(created.handle, mmio_grant).unwrap();
    assert_eq!(
        super::mmio_state(mmio_grant.handle),
        Some(DeviceState::Removed)
    );
    super::write_local_memory(created.handle, 0, &read).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_DENIED);

    // Translated DMA fails closed without a platform backend. When the boot
    // machine supplies VirtIO-IOMMU, domain creation must become available;
    // endpoint attachment remains an explicit PCI-driver operation.
    if super::iommu::available() {
        super::register_dma_domain(created.handle, 4096, 4096, 64)
            .expect("driver kit: translated DMA domain rejected with IOMMU online");
    } else {
        assert!(matches!(
            super::register_dma_domain(created.handle, 4096, 4096, 64),
            Err(DriverError::IommuUnavailable)
        ));
    }

    // The explicitly trusted early-boot path still gives WASM no CPU pointer:
    // it receives only a capability and a device-visible bus address.
    let domain = super::register_trusted_dma_domain(created.handle, 4096, 4096, 64).unwrap();
    let pmm_before = crate::memory::pmm::stats().allocated_frames;
    let allocate = request(
        kit::OPCODE_DMA_ALLOC,
        TYPE_ID_DMA_DOMAIN,
        kit::OP_DMA_ALLOC,
        512,
        domain.capability.raw(),
        kit::RIGHT_DMA_ALLOC,
        512,
        3, // bidirectional
    );
    super::write_local_memory(created.handle, 0, &allocate).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    let mut dma_grant = [0u8; 24];
    super::read_local_memory(created.handle, 512, &mut dma_grant).unwrap();
    let dma_token = u64::from_le_bytes(dma_grant[0..8].try_into().unwrap());
    let dma_bus_address = u64::from_le_bytes(dma_grant[8..16].try_into().unwrap());
    assert_ne!(dma_bus_address, 0);
    assert_eq!(
        u64::from_le_bytes(dma_grant[16..24].try_into().unwrap()),
        512
    );

    let payload = b"storage DMA stays outside the WASM address space";
    super::write_local_memory(created.handle, 1024, payload).unwrap();
    let dma_write = request(
        kit::OPCODE_DMA_WRITE,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_WRITE,
        payload.len() as u32,
        dma_token,
        kit::RIGHT_DMA_WRITE,
        32,
        1024,
    );
    super::write_local_memory(created.handle, 0, &dma_write).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);

    let sync_device = request(
        kit::OPCODE_DMA_SYNC_DEVICE,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_SYNC,
        0,
        dma_token,
        kit::RIGHT_DMA_SYNC,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &sync_device).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);

    // CPU access and release are rejected while the buffer is device-owned.
    let dma_read = request(
        kit::OPCODE_DMA_READ,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_READ,
        payload.len() as u32,
        dma_token,
        kit::RIGHT_DMA_READ,
        32,
        1152,
    );
    super::write_local_memory(created.handle, 0, &dma_read).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_BUSY);
    let release_dma = request(
        kit::OPCODE_DMA_RELEASE,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_RELEASE,
        0,
        dma_token,
        kit::RIGHT_DMA_RELEASE,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &release_dma).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_BUSY);

    let sync_cpu = request(
        kit::OPCODE_DMA_SYNC_CPU,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_SYNC,
        0,
        dma_token,
        kit::RIGHT_DMA_SYNC,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &sync_cpu).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    super::write_local_memory(created.handle, 0, &dma_read).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    let mut dma_result = [0u8; 48];
    super::read_local_memory(created.handle, 1152, &mut dma_result).unwrap();
    assert_eq!(&dma_result[..payload.len()], payload);

    // Quota is charged by actual physical allocation, not requested length.
    super::write_local_memory(created.handle, 0, &allocate).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_QUOTA);
    let dma_oob = request(
        kit::OPCODE_DMA_WRITE,
        TYPE_ID_DMA_BUFFER,
        kit::OP_DMA_WRITE,
        32,
        dma_token,
        kit::RIGHT_DMA_WRITE,
        500,
        1024,
    );
    super::write_local_memory(created.handle, 0, &dma_oob).unwrap();
    assert_eq!(
        super::run(created.handle, 64).unwrap(),
        kit::STATUS_DEVICE_RANGE
    );

    super::write_local_memory(created.handle, 0, &release_dma).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    assert_eq!(crate::memory::pmm::stats().allocated_frames, pmm_before);
    super::write_local_memory(created.handle, 0, &release_dma).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_DENIED);

    let release_domain = request(
        kit::OPCODE_DMA_DOMAIN_RELEASE,
        TYPE_ID_DMA_DOMAIN,
        kit::OP_DMA_RELEASE,
        0,
        domain.capability.raw(),
        kit::RIGHT_DMA_RELEASE,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &release_domain).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    super::write_local_memory(created.handle, 0, &allocate).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_DENIED);

    // IRQs coalesce in a bounded lock-free counter and never run WASM in IRQ context.
    let interrupt = super::register_interrupt(created.handle, 64).unwrap();
    assert!(matches!(
        super::register_interrupt(created.handle, 64),
        Err(DriverError::InvalidConfiguration)
    ));
    assert!(matches!(
        super::register_interrupt(created.handle, 47),
        Err(DriverError::InvalidConfiguration)
    ));
    let unmask = request(
        kit::OPCODE_IRQ_UNMASK,
        TYPE_ID_INTERRUPT,
        kit::OP_IRQ_CONTROL,
        0,
        interrupt.capability.raw(),
        kit::RIGHT_IRQ_CONTROL,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &unmask).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    crate::interrupts::apic::send_self_ipi(64);
    for _ in 0..100_000 {
        if super::irq::pending_for_vector(64) != 0 {
            break;
        }
        core::hint::spin_loop();
    }
    assert_eq!(super::irq::pending_for_vector(64), 1);
    for _ in 0..9_999 {
        super::irq::signal(64);
    }
    let poll_irq = request(
        kit::OPCODE_IRQ_POLL,
        TYPE_ID_INTERRUPT,
        kit::OP_IRQ_POLL,
        16,
        interrupt.capability.raw(),
        kit::RIGHT_IRQ_POLL,
        1280,
        0,
    );
    super::write_local_memory(created.handle, 0, &poll_irq).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    let mut irq_result = [0u8; 16];
    super::read_local_memory(created.handle, 1280, &mut irq_result).unwrap();
    assert_eq!(
        u32::from_le_bytes(irq_result[0..4].try_into().unwrap()),
        10_000
    );
    assert_eq!(u64::from_le_bytes(irq_result[8..16].try_into().unwrap()), 0);

    let release_irq = request(
        kit::OPCODE_IRQ_RELEASE,
        TYPE_ID_INTERRUPT,
        kit::OP_IRQ_RELEASE,
        0,
        interrupt.capability.raw(),
        kit::RIGHT_IRQ_RELEASE,
        0,
        0,
    );
    super::write_local_memory(created.handle, 0, &release_irq).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_OK);
    super::irq::signal(64);
    super::write_local_memory(created.handle, 0, &poll_irq).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_DENIED);

    super::close_capability(created.handle, created.console).unwrap();
    super::write_local_memory(created.handle, 0, &log).unwrap();
    assert_eq!(super::run(created.handle, 64).unwrap(), kit::STATUS_DENIED);

    // Fuel is enforced even though the admitted profile has no unbounded control flow.
    assert_eq!(
        super::run(created.handle, 1),
        Err(DriverError::Wasm(wasm::WasmError::FuelExhausted)),
    );
    assert_eq!(
        super::state(created.handle),
        Some(DriverState::Trapped(wasm::WasmError::FuelExhausted)),
    );

    let mut bad_magic = module.clone();
    bad_magic[0] = 0xff;
    assert!(matches!(
        super::create(&bad_magic, 1, 8),
        Err(DriverError::Wasm(wasm::WasmError::BadMagic))
    ));
    let unbounded = driver_module(&[0x41, 0, 0x10, 0, 0x0b], false);
    assert!(matches!(
        super::create(&unbounded, 1, 8),
        Err(DriverError::Wasm(wasm::WasmError::InvalidMemory))
    ));
    let forbidden = driver_module(&[0x40, 0, 0x0b], true); // memory.grow
    assert!(matches!(
        super::create(&forbidden, 1, 8),
        Err(DriverError::Wasm(wasm::WasmError::InvalidOpcode))
    ));
    crate::serial_log!(
        "WASM driver kit: PASS (validation, local memory, fuel, caps, MMIO, DMA lifecycle/quota, IRQ flood/revocation)"
    );
}

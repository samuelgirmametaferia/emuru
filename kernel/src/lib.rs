#![no_std]
#![no_main]

extern crate alloc;

pub mod agent;
pub mod ark;
pub mod display;
pub mod driver;
pub mod events;
pub mod fs_service;
pub mod gpu;
pub mod init;
pub mod input;
pub mod interrupts;
pub mod ipc;
pub mod loader;
pub mod memory;
pub mod net;
pub mod objects;
pub mod panic;
pub mod platform;
pub mod process;
pub mod random;
pub mod rayleigh;
pub mod scheduler;
pub mod serial;
pub mod shell;
pub mod sleep;
pub mod splash;
pub mod storage;
pub mod sync;
pub mod sysinfo;
pub mod test_harness;
pub mod topic;
pub mod trace;
pub mod user;
pub mod usr;
pub mod waitset;
pub mod wm;

// C-compatible structs matching bootloader layouts
#[repr(C)]
pub struct FramebufferT {
    pub base_addr: u64,
    pub size: u64,
    pub width: u32,
    pub height: u32,
    pub pixels_per_scanline: u32,
    pub pixel_format: u32,
}

#[repr(C)]
pub struct MmpT {
    pub map_addr: u64,
    pub map_size: u64,
    pub desc_size: u64,
    pub desc_version: u32,
    pub map_key: u64,
}

#[repr(C)]
pub struct BootInfoT {
    pub magic: u32,
    pub framebuffer: FramebufferT,
    pub mmp: MmpT,
    pub acpi_rsdp: u64,
    pub kernel_phys_base: u64,
    pub kernel_phys_size: u64,
    pub hhdm_offset: u64, // Higher Half Direct Map base offset
    pub system_package_addr: u64,
    pub system_package_size: u64,
    pub flags: u64, // BOOT_FLAG_*
}

/// The loader saw 't' pressed: start the text console instead of the desktop.
const BOOT_FLAG_CONSOLE: u64 = 1;

// Kernel entry point
#[no_mangle]
pub unsafe extern "win64" fn kernel_main(boot_info: *const BootInfoT) -> ! {
    trace::record(trace::Event::KernelEntry, 0);
    shell::CONSOLE_REQUESTED.store(
        (*boot_info).flags & BOOT_FLAG_CONSOLE != 0,
        core::sync::atomic::Ordering::Relaxed,
    );
    serial_log!(
        "kernel_main: entry at {:#x}",
        kernel_main as *const () as usize
    );

    if !boot_info.is_null() && (*boot_info).magic == 0x53544C42 {
        serial_log!("kernel_main: boot_info valid");

        // Register boot info globally for panic handler
        panic::init(boot_info);

        let fb = &(*boot_info).framebuffer;
        let hhdm_offset = (*boot_info).hhdm_offset;

        serial_log!(
            "kernel_main: fb={:#x} {}x{} hhdm={:#x}",
            fb.base_addr,
            fb.width,
            fb.height,
            hhdm_offset
        );

        if fb.base_addr != 0 {
            let fb_ptr = fb.base_addr as *mut u32;
            let _width = fb.width;
            let height = fb.height;
            let stride = fb.pixels_per_scanline;

            // Clear the screen
            let total_pixels = (stride * height) as usize;
            for i in 0..total_pixels {
                *fb_ptr.add(i) = 0x001E1E2E;
            }

            // Initialize Memory Subsystem & Global Allocator
            trace::phase_begin(trace::BootPhase::Memory);
            serial_log!("kernel_main: memory::init begin");
            memory::init(&(*boot_info).mmp, fb.base_addr, fb.size, hhdm_offset);
            trace::record(trace::Event::MemoryReady, 0);
            trace::phase_end(trace::BootPhase::Memory);
            serial_log!("kernel_main: memory::init done");

            // Initialize Hardware Interrupts
            trace::phase_begin(trace::BootPhase::Interrupts);
            serial_log!("kernel_main: interrupts::init begin");
            interrupts::init(hhdm_offset, (*boot_info).acpi_rsdp);
            trace::record(trace::Event::InterruptsReady, 0);
            trace::phase_end(trace::BootPhase::Interrupts);
            serial_log!("kernel_main: interrupts::init done");

            // Install the universal scan-out backend after the allocator is
            // online. Userspace receives a capability, never this address.
            trace::phase_begin(trace::BootPhase::DisplayAndDrivers);
            display::init(fb).expect("basic display initialization failed");
            match driver::svga::probe(fb.width, fb.height, fb.base_addr) {
                Ok(true) => {
                    gpu::register_native_display(fb.width, fb.height, fb.size)
                        .expect("native GPU catalog registration failed");
                    driver::svga::settle_mode();
                }
                Ok(false) => serial_log!("svga: unavailable; firmware scanout remains active"),
                Err(error) => serial_log!(
                    "svga: acceleration disabled ({:?}); firmware scanout remains active",
                    error
                ),
            }
            match driver::virtio_iommu::probe() {
                Ok(true) => {}
                Ok(false) => serial_log!("virtio-iommu: unavailable; translated DMA disabled"),
                Err(error) => serial_log!(
                    "virtio-iommu: probe failed ({:?}); translated DMA disabled",
                    error
                ),
            }
            match driver::virtio_gpu::probe() {
                Ok(Some(info)) => gpu::register_virtio_display(
                    info.width,
                    info.height,
                    driver::virtio_gpu::presentation_stats().accelerated_3d,
                )
                .expect("virtio-gpu catalog registration failed"),
                Ok(None) => {
                    serial_log!("virtio-gpu: no compatible device; software adapter active")
                }
                Err(error) => serial_log!(
                    "virtio-gpu: probe failed ({:?}); software adapter remains active",
                    error
                ),
            }
            driver::virtio_input::probe();
            if driver::nic::probe() {
                // Usually answered within a few milliseconds; if not, boot goes
                // on and the lease is taken whenever the server gets to it.
                net::request_lease(300_000);
            } else {
                serial_log!("net: no network device");
            }
            trace::phase_end(trace::BootPhase::DisplayAndDrivers);

            let package_size = usize::try_from((*boot_info).system_package_size)
                .expect("system package does not fit this architecture");
            assert!(
                (*boot_info).system_package_addr != 0 && package_size >= 64,
                "bootloader did not supply a system package"
            );
            let package = core::slice::from_raw_parts(
                (*boot_info).system_package_addr as *const u8,
                package_size,
            );
            trace::phase_begin(trace::BootPhase::Storage);
            storage::runtime::initialize_system(package)
                .expect("persistent root ObjectFS initialization failed");
            trace::phase_end(trace::BootPhase::Storage);

            // The production driver set is filesystem-backed. Each module is
            // validated and invoked independently so an optional driver
            // failure cannot prevent the rest of the system from booting.
            unsafe {
                driver::load_system_driver_index("/system/drivers/index");
            }

            // Production initialization is explicit and independent of the
            // verification harness. Test images run the destructive
            // scheduler tests behind a build feature; release images never run
            // those tests or depend on them for SMP/scheduler availability.
            #[cfg(not(feature = "boot-tests"))]
            {
                trace::phase_begin(trace::BootPhase::Scheduler);
                scheduler::init();
                trace::record(trace::Event::SchedulerReady, 0);
                trace::phase_end(trace::BootPhase::Scheduler);
                trace::phase_begin(trace::BootPhase::Smp);
                let topology = platform::acpi::cpu_topology((*boot_info).acpi_rsdp, hhdm_offset);
                scheduler::smp::boot_aps(hhdm_offset, &topology)
                    .expect("production SMP initialization failed");
                trace::record(
                    trace::Event::SmpReady,
                    scheduler::smp::ACTIVE_CORES.load(core::sync::atomic::Ordering::Acquire) as u64,
                );
                trace::phase_end(trace::BootPhase::Smp);
                serial::defer();
            }

            // The in-kernel test suite.
            #[cfg(feature = "boot-tests")]
            {
                serial_log!("kernel_main: test_harness begin");
                test_harness::run_memory_tests(fb, hhdm_offset);
                serial_log!("kernel_main: test_harness done");
            }
            rayleigh::init();
            trace::phase_begin(trace::BootPhase::Userspace);
            trace::record(trace::Event::UserspaceStart, 0);
            trace::phase_end(trace::BootPhase::Userspace);
            shell::launch();
        } else {
            serial_log!("kernel_main: framebuffer base_addr is 0, halting");
        }
    } else {
        serial_log!("kernel_main: invalid boot_info, halting");
    }

    loop {
        core::arch::asm!("hlt", options(nomem, nostack, preserves_flags));
    }
}

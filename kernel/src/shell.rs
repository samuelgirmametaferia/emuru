//! First-process launcher (init or the text console) and boot smoke tests.

use crate::process::CreatedProcess;

const SHELL_BOOT_MAGIC: u64 = 0x4853_4d45_5255_4d45;
const SHELL_FLAG_SMOKE_TEST: u32 = 1;

#[repr(C)]
struct ShellBootstrap {
    magic: u64,
    console_capability: u64,
    display_capability: u64,
    input_capability: u64,
    ark_capability: u64,
    launcher_capability: u64,
    root_namespace_capability: u64,
    gpu_capability: u64,
    waitset_capability: u64,
    principal: u64,
    width: u32,
    height: u32,
    flags: u32,
    reserved: u32,
    /// The network stack (the first process hands it on by spawn grant).
    network_capability: u64,
    topic_capability: u64,
}

/// Runs a packaged libc program synchronously with explicit capabilities and
/// requires a clean exit. Used by the boot suite only.
unsafe fn run_smoke_program(
    path: &str,
    arguments: &[u8],
    grant: impl FnOnce(&CreatedProcess, &mut crate::init::AppBootstrap) -> Result<(), &'static str>,
) -> Result<(), &'static str> {
    let created = crate::process::create()?;
    let mut bootstrap = crate::init::AppBootstrap::new(&created, 0);
    bootstrap.set_arguments(arguments)?;
    grant(&created, &mut bootstrap)?;
    let image = crate::storage::runtime::read(path)?;
    let loaded = crate::loader::load_elf(created, &image, 16, bootstrap.as_bytes())?;
    let result = crate::loader::run(loaded);
    if result != 0
        || crate::process::state(created.process) != Some(crate::objects::ProcessState::Exited(0))
    {
        crate::serial_log!("smoke: {} exited with {:#x}", path, result);
        return Err("smoke: ring-3 program failed");
    }
    Ok(())
}

unsafe fn gpu_grant(created: &CreatedProcess) -> Result<u64, &'static str> {
    Ok(crate::process::issue_object_capability(
        created.process,
        crate::objects::Rights::from_bits(
            crate::gpu::SURFACE_CREATE_RIGHTS | crate::gpu::GPU_RIGHT_ADAPTER_QUERY,
        ),
        crate::gpu::adapter_authority(),
    )?
    .raw())
}

unsafe fn libc_smoke_test() -> Result<(), &'static str> {
    run_smoke_program("/system/bin/libc-demo", b"", |_, _| Ok(()))?;
    crate::serial_log!("libc: CRT, allocator, strings, stdio, capability console: PASS");
    Ok(())
}

unsafe fn media_smoke_test() -> Result<(), &'static str> {
    run_smoke_program(
        "/system/bin/media",
        b"--test=/data/emuru-demo.mp4",
        |created, boot| {
            boot.gpu_capability = gpu_grant(created)?;
            boot.filesystem_capability = crate::process::issue_object_capability(
                created.process,
                crate::objects::Rights::from_bits(crate::fs_service::ROOT_OPEN_RIGHT),
                crate::fs_service::root_authority(),
            )?
            .raw();
            boot.input_capability = crate::process::issue_object_capability(
                created.process,
                crate::objects::Rights::from_bits(crate::input::INPUT_READ_RIGHT),
                crate::input::authority(),
            )?
            .raw();
            Ok(())
        },
    )?;
    crate::serial_log!("PERF_REPORT media first-frame decode/present PASS");
    Ok(())
}

unsafe fn fps_smoke_test() -> Result<(), &'static str> {
    run_smoke_program("/system/bin/fps", b"--once", |created, boot| {
        boot.gpu_capability = gpu_grant(created)?;
        Ok(())
    })
}

unsafe fn load_image(
    flags: u32,
    image: &[u8],
) -> Result<
    (
        CreatedProcess,
        crate::loader::LoadedProcess,
        crate::objects::CapabilityToken,
    ),
    &'static str,
> {
    let info = crate::display::info().ok_or("shell: display unavailable")?;
    let created = crate::process::create()?;
    let shell_caps = crate::process::issue_system_shell_capabilities(created)?;
    let bootstrap = ShellBootstrap {
        magic: SHELL_BOOT_MAGIC,
        console_capability: created.console.raw(),
        display_capability: shell_caps.display.raw(),
        input_capability: shell_caps.input.raw(),
        ark_capability: shell_caps.ark.raw(),
        launcher_capability: shell_caps.launcher.raw(),
        root_namespace_capability: shell_caps.root_namespace.raw(),
        gpu_capability: shell_caps.gpu.raw(),
        waitset_capability: shell_caps.waitset.raw(),
        principal: created.principal.get(),
        width: info.width,
        height: info.height,
        flags,
        reserved: 0,
        network_capability: crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::net::NETWORK_RIGHTS),
            crate::net::authority(),
        )
        .map(|token| token.raw())
        .unwrap_or(0),
        topic_capability: crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::topic::SPACE_RIGHTS),
            crate::topic::space_authority(),
        )
        .map(|token| token.raw())
        .unwrap_or(0),
    };
    let bootstrap_bytes = core::slice::from_raw_parts(
        &bootstrap as *const ShellBootstrap as *const u8,
        core::mem::size_of::<ShellBootstrap>(),
    );
    let loaded = match crate::loader::load_elf(created, image, 64, bootstrap_bytes) {
        Ok(loaded) => loaded,
        Err(error) => {
            let _ = crate::process::close_capability(created.process, shell_caps.display);
            return Err(error);
        }
    };
    Ok((created, loaded, shell_caps.display))
}

/// Exercises the exact ELF image, loader, capabilities, syscalls, and first
/// render used by normal boot, but asks the userspace program to exit after its
/// first frame so the automated boot suite can continue.
pub unsafe fn smoke_test() -> Result<(), &'static str> {
    let presentation_before = crate::driver::virtio_gpu::presentation_stats();
    let acceleration_before = crate::driver::svga::stats();
    let queue_before = crate::display::presentation_queue_stats();
    let image = crate::storage::runtime::read("/system/console")?;
    let (created, loaded, display_lease) = load_image(SHELL_FLAG_SMOKE_TEST, &image)?;
    let result = crate::loader::run(loaded);
    crate::process::close_capability(created.process, display_lease)?;
    if result != 0
        || crate::process::state(created.process) != Some(crate::objects::ProcessState::Exited(0))
    {
        return Err("shell: ELF smoke process failed");
    }
    if !crate::display::wait_for_completion(queue_before.completed.saturating_add(1), 45_000_000) {
        return Err("shell: asynchronous presentation worker timed out");
    }
    let queue_after = crate::display::presentation_queue_stats();
    if (1..crate::scheduler::percpu::MAX_CPUS).any(crate::scheduler::percpu::is_cpu_online)
        && (!queue_after.asynchronous
            || queue_after.completed <= queue_before.completed
            || queue_after.high_water == 0)
    {
        return Err("shell: SMP presentation queue did not advance");
    }
    let presentation_after = crate::driver::virtio_gpu::presentation_stats();
    let acceleration_after = crate::driver::svga::stats();
    if presentation_before.ready
        && (presentation_after.faulted
            || presentation_after.frames <= presentation_before.frames
            || presentation_after.completed_fence <= presentation_before.completed_fence
            || presentation_after.queue_interrupts <= presentation_before.queue_interrupts)
    {
        return Err("shell: fenced MSI-X GPU presentation did not complete");
    }
    if presentation_after.accelerated_3d
        && presentation_after.gpu_filled_rectangles <= presentation_before.gpu_filled_rectangles
    {
        return Err("shell: VirGL compositor did not execute display primitives");
    }
    if acceleration_before.ready
        && (acceleration_after.faulted
            || acceleration_after.commands <= acceleration_before.commands
            || acceleration_after.completed_batches <= acceleration_before.completed_batches)
    {
        return Err("shell: native GPU did not execute the first frame");
    }
    fps_smoke_test()?;
    media_smoke_test()?;
    libc_smoke_test()?;
    let cycles_per_us = crate::scheduler::cycles_per_us().max(1);
    let completed_delta = queue_after
        .completed
        .saturating_sub(queue_before.completed)
        .max(1);
    let render_cycles = queue_after
        .total_render_cycles
        .saturating_sub(queue_before.total_render_cycles);
    crate::serial_log!(
        "PERF_REPORT display avg={}us last={}us max={}us completed={} queue-high={} VirGL-fills={} fill-batches={}",
        render_cycles / completed_delta / cycles_per_us,
        queue_after.last_render_cycles / cycles_per_us,
        queue_after.max_render_cycles / cycles_per_us,
        completed_delta,
        queue_after.high_water,
        presentation_after.gpu_filled_rectangles.saturating_sub(presentation_before.gpu_filled_rectangles),
        presentation_after.gpu_fill_batches.saturating_sub(presentation_before.gpu_fill_batches),
    );
    crate::serial_log!(
        "system shell: PASS (ELF64 ring 3, async={} queue-high={} completed={}, GPU visuals={} commands={} pixels={} batches={}, VirtIO ready={} isolated={} frames={} uploads={} VirGL-fills={} fill-batches={} fence={} IRQs={})",
        queue_after.asynchronous,
        queue_after.high_water,
        queue_after.completed,
        acceleration_after.ready,
        acceleration_after.commands,
        acceleration_after.pixels,
        acceleration_after.completed_batches,
        presentation_after.ready,
        presentation_after.iommu_isolated,
        presentation_after.frames,
        presentation_after.rectangles,
        presentation_after.gpu_filled_rectangles,
        presentation_after.gpu_fill_batches,
        presentation_after.completed_fence,
        presentation_after.queue_interrupts
    );
    Ok(())
}

/// Set at boot to get the text console on a machine that could run the desktop.
pub static CONSOLE_REQUESTED: core::sync::atomic::AtomicBool =
    core::sync::atomic::AtomicBool::new(false);

/// Starts the real shell as the first production scheduler task. Timer return
/// performs the initial ring transition; from that point the shell follows the
/// same preemption, syscall, fault, and lifecycle paths as every application.
pub unsafe fn launch() -> ! {
    crate::scheduler::reset_task_runtime();
    // With a Rayleigh backend, on the GPU or the CPU, pid 1 is `/system/init`:
    // it starts the chosen rice, restarts it if it dies, performs rice
    // switches and reaps orphans. Without a display, or when 't' was pressed at
    // boot, pid 1 is the text console: a terminal emulator running
    // /system/bin/sh, the same shell every graphical terminal runs.
    let read = |path: &str| crate::storage::runtime::read(path).ok();
    let graphical = crate::rayleigh::backend() != crate::rayleigh::BACKEND_NONE
        && !CONSOLE_REQUESTED.load(core::sync::atomic::Ordering::Relaxed);
    let (path, image) = if graphical {
        ("/system/init", read("/system/init"))
    } else {
        ("/system/console", read("/system/console"))
    };
    // A graphical image without init still has the console to fall back to.
    let (path, image) = match image {
        Some(image) => (path, Some(image)),
        None => ("/system/console", read("/system/console")),
    };
    let loaded_shell = match image {
        Some(image) => load_image(0, &image),
        None => Err("shell: no first process image"),
    };
    crate::serial_log!("first process: {}", path);
    match loaded_shell {
        Ok((_created, loaded, _display_lease)) => match crate::loader::spawn(loaded, 32) {
            Ok(spawned) => {
                crate::process::set_adopter(spawned.created.process);
                crate::sysinfo::note_spawn(
                    spawned.created.pid,
                    0,
                    path.rsplit('/').next().unwrap_or(path),
                );
                crate::serial_log!(
                    "system shell scheduled: pid={} tid={}",
                    spawned.created.pid,
                    spawned.tid
                );
                crate::scheduler::set_preemption_enabled(true);
                // The timer path intentionally leaves CPUs with no current
                // thread in their kernel worker/idle context. Enter the first
                // user task through the full interrupt-return path so CS/SS,
                // CR3, GS, and the privilege stacks all change atomically.
                // Enter the first task synchronously through the scheduler's
                // full interrupt frame. A self-IPI is only a doorbell and can
                // be lost while the BSP is still completing its kernel boot
                // handoff; INT is deterministic and returns here only if no
                // runnable task was selected.
                core::arch::asm!("int 0x80", options(nomem, nostack));
                crate::serial_log!("system shell: first-task dispatch returned unexpectedly");
            }
            Err(error) => crate::serial_log!("system shell task creation failed: {}", error),
        },
        Err(error) => crate::serial_log!("system shell launch failed: {}", error),
    }
    loop {
        core::arch::asm!("hlt", options(nomem, nostack, preserves_flags));
    }
}

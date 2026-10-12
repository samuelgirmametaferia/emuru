//! Capability-gated process launcher used by the first userspace init shell.

use crate::objects::{
    AuthorityRecord, EmuruHandle, PolicyId, TypedHandle, TYPE_ID_PROCESS_LAUNCHER,
};
use alloc::boxed::Box;
use core::sync::atomic::{AtomicPtr, Ordering};

pub const PROCESS_SPAWN_OPERATION: u8 = 1;
pub const PROCESS_WAIT_OPERATION: u8 = 2;
pub const PROCESS_REAP_OPERATION: u8 = 3;
pub const PROCESS_SPAWN_RIGHT: u64 = 1 << 0;
pub const PROCESS_WAIT_RIGHT: u64 = 1 << 1;
pub const SPAWN_FLAG_CONSOLE: u16 = 1 << 0;
pub const SPAWN_FLAG_STDIN_PIPE: u16 = 1 << 1;
pub const SPAWN_FLAG_GPU_SURFACE: u16 = 1 << 2;
pub const SPAWN_FLAG_FILESYSTEM_READ: u16 = 1 << 3;
pub const SPAWN_FLAG_INPUT: u16 = 1 << 4;
pub const SPAWN_REQUEST_VERSION: u16 = 1;
pub const APP_BOOT_MAGIC: u64 = 0x5041_5050_5255_4d45;

static LAUNCHER_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct SpawnRequest {
    pub version: u16,
    pub flags: u16,
    pub path_length: u16,
    pub argument_length: u16,
    pub path: [u8; 96],
    pub argument: [u8; 96],
    pub pid: u64,
    pub result: u64,
    pub stdin_capability: u64,
    pub stdout_capability: u64,
    pub gpu_capability: u64,
    pub filesystem_capability: u64,
    pub input_capability: u64,
}

#[repr(C, packed)]
struct AppBootstrap {
    magic: u64,
    console_capability: u64,
    stdin_capability: u64,
    stdout_capability: u64,
    principal: u64,
    argument_length: u32,
    reserved: u32,
    argument: [u8; 128],
    gpu_capability: u64,
    filesystem_capability: u64,
    input_capability: u64,
    cycles_per_us: u64,
    display_width: u32,
    display_height: u32,
}

pub fn authority() -> &'static AuthorityRecord {
    let existing = LAUNCHER_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_PROCESS_LAUNCHER, 1);
    let policy = PolicyId::new(0x454d_5552_5549_4e49).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match LAUNCHER_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        leaked,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*leaked },
        Err(winner) => {
            unsafe { drop(Box::from_raw(leaked)) };
            unsafe { &*winner }
        }
    }
}

pub unsafe fn spawn(
    parent: TypedHandle<crate::objects::ProcessObject>,
    request: &mut SpawnRequest,
) -> Result<(), &'static str> {
    if request.version != SPAWN_REQUEST_VERSION
        || request.flags
            & !(SPAWN_FLAG_CONSOLE
                | SPAWN_FLAG_STDIN_PIPE
                | SPAWN_FLAG_GPU_SURFACE
                | SPAWN_FLAG_FILESYSTEM_READ
                | SPAWN_FLAG_INPUT)
            != 0
        || request.flags & SPAWN_FLAG_CONSOLE == 0
        || request.flags & SPAWN_FLAG_STDIN_PIPE == 0 && request.stdin_capability != 0
        || request.flags & SPAWN_FLAG_STDIN_PIPE != 0 && request.stdin_capability == 0
        || request.flags & SPAWN_FLAG_GPU_SURFACE == 0 && request.gpu_capability != 0
        || request.flags & SPAWN_FLAG_GPU_SURFACE != 0 && request.gpu_capability == 0
        || request.flags & SPAWN_FLAG_FILESYSTEM_READ == 0 && request.filesystem_capability != 0
        || request.flags & SPAWN_FLAG_FILESYSTEM_READ != 0 && request.filesystem_capability == 0
        || request.flags & SPAWN_FLAG_INPUT == 0 && request.input_capability != 0
        || request.flags & SPAWN_FLAG_INPUT != 0 && request.input_capability == 0
        || request.path_length == 0
        || request.path_length as usize > request.path.len()
        || request.argument_length as usize > request.argument.len()
    {
        return Err("init: invalid spawn request");
    }
    let path = core::str::from_utf8(&request.path[..request.path_length as usize])
        .map_err(|_| "init: path is not UTF-8")?;
    if !path.starts_with("/system/bin/") {
        return Err("init: executable outside authorized package namespace");
    }
    let image = crate::storage::runtime::read(path)?;
    if request.flags & SPAWN_FLAG_GPU_SURFACE != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.gpu_capability)
            .ok_or("init: invalid GPU capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(
                crate::gpu::SURFACE_CREATE_RIGHTS | crate::gpu::GPU_RIGHT_ADAPTER_QUERY,
            ),
            crate::objects::TYPE_ID_GPU_ADAPTER,
        )?;
    }
    if request.flags & SPAWN_FLAG_FILESYSTEM_READ != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.filesystem_capability)
            .ok_or("init: invalid filesystem capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(crate::fs_service::ROOT_OPEN_RIGHT),
            crate::objects::TYPE_ID_ROOT_NAMESPACE,
        )?;
    }
    if request.flags & SPAWN_FLAG_INPUT != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.input_capability)
            .ok_or("init: invalid input capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(crate::input::INPUT_READ_RIGHT),
            crate::objects::TYPE_ID_KEYBOARD_INPUT,
        )?;
    }
    let created = crate::process::create()?;
    crate::process::set_parent(created.process, parent)?;
    let stdin = if request.flags & SPAWN_FLAG_STDIN_PIPE != 0 {
        let source = crate::objects::CapabilityToken::from_raw(request.stdin_capability)
            .ok_or("init: invalid stdin capability")?;
        crate::ipc::transfer_reader(parent, source, created.process)?.raw()
    } else {
        0
    };
    let (stdout_read, stdout_write) = crate::ipc::create_for_processes(parent, created.process)?;
    let gpu = if request.flags & SPAWN_FLAG_GPU_SURFACE != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(
                crate::gpu::SURFACE_CREATE_RIGHTS | crate::gpu::GPU_RIGHT_ADAPTER_QUERY,
            ),
            crate::gpu::adapter_authority(),
        )?
        .raw()
    } else {
        0
    };
    let filesystem = if request.flags & SPAWN_FLAG_FILESYSTEM_READ != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::fs_service::ROOT_OPEN_RIGHT),
            crate::fs_service::root_authority(),
        )?
        .raw()
    } else {
        0
    };
    let input = if request.flags & SPAWN_FLAG_INPUT != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::input::INPUT_READ_RIGHT),
            crate::input::authority(),
        )?
        .raw()
    } else {
        0
    };
    let display = crate::display::info().ok_or("init: display unavailable")?;
    let mut bootstrap = AppBootstrap {
        magic: APP_BOOT_MAGIC,
        console_capability: created.console.raw(),
        stdin_capability: stdin,
        stdout_capability: stdout_write.raw(),
        principal: created.principal.get(),
        argument_length: request.argument_length as u32,
        reserved: 0,
        argument: [0; 128],
        gpu_capability: gpu,
        filesystem_capability: filesystem,
        input_capability: input,
        cycles_per_us: crate::scheduler::cycles_per_us(),
        display_width: display.width,
        display_height: display.height,
    };
    bootstrap.argument[..request.argument_length as usize]
        .copy_from_slice(&request.argument[..request.argument_length as usize]);
    let bytes = core::slice::from_raw_parts(
        &bootstrap as *const AppBootstrap as *const u8,
        core::mem::size_of::<AppBootstrap>(),
    );
    let loaded = crate::loader::load_elf(created, &image, 16, bytes)?;
    let spawned = crate::loader::spawn(loaded, 64)?;
    request.pid = spawned.created.pid;
    request.result = 0;
    request.stdout_capability = stdout_read.raw();
    crate::serial_log!(
        "init: spawned {} as pid={} tid={} parent={}",
        path,
        spawned.created.pid,
        spawned.tid,
        parent.as_u64()
    );
    Ok(())
}

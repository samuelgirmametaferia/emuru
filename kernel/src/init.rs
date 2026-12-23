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
/// Delegates process launch/wait authority. The parent proves it holds that
/// authority by making this very spawn call with its launcher capability.
pub const SPAWN_FLAG_LAUNCHER: u16 = 1 << 5;
/// Upgrades the delegated filesystem capability to open/list/create rights.
pub const SPAWN_FLAG_FILESYSTEM_WRITE: u16 = 1 << 6;
/// Delegates an attenuated ark capability (request right only, never trace
/// or audit rights) so a shell running inside an app can still reach the
/// broker. The parent must itself hold ARK_REQUEST_RIGHT.
pub const SPAWN_FLAG_ARK: u16 = 1 << 7;
/// Adds the trace-read right to the delegated ark capability (requires
/// SPAWN_FLAG_ARK). The parent must itself hold trace-read: a right can be
/// handed down, never minted.
pub const SPAWN_FLAG_TRACE: u16 = 1 << 8;
/// Hands the parent's live elevation lease to the child. Without it a child
/// always starts unelevated, even inside an elevated shell.
pub const SPAWN_FLAG_LEASE: u16 = 1 << 9;
/// Hands on the network-stack capability (connect, UDP). The parent must hold it.
pub const SPAWN_FLAG_NETWORK: u16 = 1 << 10;
/// Hands on the topic space (find, open, publish). The parent must hold it.
pub const SPAWN_FLAG_TOPICS: u16 = 1 << 11;
pub const SPAWN_REQUEST_VERSION: u16 = 3;

/// Rights on the ark capability a spawn delegates.
fn ark_rights(flags: u16) -> u64 {
    crate::ark::ARK_REQUEST_RIGHT
        | if flags & SPAWN_FLAG_TRACE != 0 {
            crate::ark::TRACE_READ_RIGHT
        } else {
            0
        }
}
pub const SPAWN_EXT_BYTES: usize = 1536;
/// Terminates a process named by a process-control capability (or, through
/// the ark broker, a descendant named by pid).
pub const PROCESS_KILL_OPERATION: u8 = 4;
/// Creates a pipe owned by the caller. Pipes are launcher objects: only a
/// process that may start children may wire them together.
pub const PROCESS_PIPE_OPERATION: u8 = 5;
/// Rights carried by the per-child process-control capability returned from
/// spawn. The parent can attenuate or hand it on like any other object.
pub const PROCESS_CONTROL_TERMINATE_RIGHT: u64 = 1 << 0;
pub const PROCESS_CONTROL_INSPECT_RIGHT: u64 = 1 << 1;
/// Value of AppBootstrap.layout when the ark/ext fields follow `pid`. The
/// magic is unchanged so raw programs that only read the v1 prefix still run.
pub const APP_BOOTSTRAP_LAYOUT_EXT: u32 = 2;
/// "EMURUAP2": the single application bootstrap layout (AppBootstrap).
pub const APP_BOOT_MAGIC: u64 = 0x3250_4155_5255_4d45;

static LAUNCHER_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

/// The one spawn request ABI. Arguments and the environment travel together
/// in `ext`: the argument string, a NUL, then NUL-terminated NAME=VALUE
/// entries ending with an empty entry.
#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct SpawnRequest {
    pub version: u16,
    pub flags: u16,
    pub path_length: u16,
    pub ext_length: u16,
    pub path: [u8; 96],
    pub pid: u64,
    pub result: u64,
    pub stdin_capability: u64,
    pub stdout_capability: u64,
    pub gpu_capability: u64,
    pub filesystem_capability: u64,
    pub input_capability: u64,
    /// In: the parent's ark capability when SPAWN_FLAG_ARK is set.
    pub ark_capability: u64,
    /// Out: process-control capability naming the new child.
    pub control_capability: u64,
    /// In: the parent's network capability when SPAWN_FLAG_NETWORK is set.
    pub network_capability: u64,
    /// In: the parent's topic-space capability when SPAWN_FLAG_TOPICS is set.
    pub topic_capability: u64,
    pub ext: [u8; SPAWN_EXT_BYTES],
}

/// The one application bootstrap ABI, mapped read-only at process start.
#[repr(C, packed)]
pub struct AppBootstrap {
    pub magic: u64,
    pub principal: u64,
    pub pid: u64,
    pub parent_pid: u64,
    pub console_capability: u64,
    pub stdin_capability: u64,
    pub stdout_capability: u64,
    pub gpu_capability: u64,
    pub filesystem_capability: u64,
    pub input_capability: u64,
    pub launcher_capability: u64,
    pub ark_capability: u64,
    pub network_capability: u64,
    pub topic_capability: u64,
    pub cycles_per_us: u64,
    pub display_width: u32,
    pub display_height: u32,
    pub ext_length: u32,
    pub reserved: u32,
    pub ext: [u8; SPAWN_EXT_BYTES],
}

impl AppBootstrap {
    /// A bootstrap carrying only the console; callers add capabilities.
    pub fn new(created: &crate::process::CreatedProcess, parent_pid: u64) -> Box<Self> {
        let (width, height) = crate::display::info()
            .map(|d| (d.width, d.height))
            .unwrap_or((0, 0));
        Box::new(Self {
            magic: APP_BOOT_MAGIC,
            principal: created.principal.get(),
            pid: created.pid,
            parent_pid,
            console_capability: created.console.raw(),
            stdin_capability: 0,
            stdout_capability: 0,
            gpu_capability: 0,
            filesystem_capability: 0,
            input_capability: 0,
            launcher_capability: 0,
            ark_capability: 0,
            network_capability: 0,
            topic_capability: 0,
            cycles_per_us: crate::scheduler::cycles_per_us(),
            display_width: width,
            display_height: height,
            ext_length: 0,
            reserved: 0,
            ext: [0; SPAWN_EXT_BYTES],
        })
    }

    /// Sets the argument string (with an empty environment).
    pub fn set_arguments(&mut self, arguments: &[u8]) -> Result<(), &'static str> {
        if arguments.len() + 2 > SPAWN_EXT_BYTES {
            return Err("init: arguments too long");
        }
        self.ext[..arguments.len()].copy_from_slice(arguments);
        self.ext[arguments.len()] = 0;
        self.ext[arguments.len() + 1] = 0;
        self.ext_length = arguments.len() as u32 + 2;
        Ok(())
    }

    pub fn as_bytes(&self) -> &[u8] {
        unsafe {
            core::slice::from_raw_parts(
                self as *const Self as *const u8,
                core::mem::size_of::<Self>(),
            )
        }
    }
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
                | SPAWN_FLAG_INPUT
                | SPAWN_FLAG_LAUNCHER
                | SPAWN_FLAG_FILESYSTEM_WRITE
                | SPAWN_FLAG_ARK
                | SPAWN_FLAG_TRACE
                | SPAWN_FLAG_LEASE
                | SPAWN_FLAG_NETWORK
                | SPAWN_FLAG_TOPICS)
            != 0
        || request.flags & SPAWN_FLAG_FILESYSTEM_WRITE != 0
            && request.flags & SPAWN_FLAG_FILESYSTEM_READ == 0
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
        || request.ext_length as usize > SPAWN_EXT_BYTES
        || request.flags & SPAWN_FLAG_ARK == 0 && request.ark_capability != 0
        || request.flags & SPAWN_FLAG_ARK != 0 && request.ark_capability == 0
    {
        return Err("init: invalid spawn request");
    }
    let path = core::str::from_utf8(&request.path[..request.path_length as usize])
        .map_err(|_| "init: path is not UTF-8")?;
    // Command-line tools live in /system/bin, graphical applications in
    // /system/apps; desktops (rices) in /system/rices/<name>/desktop.
    let rice_desktop = path
        .strip_prefix("/system/rices/")
        .and_then(|rest| rest.strip_suffix("/desktop"))
        .is_some_and(|name| !name.is_empty() && !name.contains('/') && !name.contains(".."));
    let package_program = (path.starts_with("/system/bin/") || path.starts_with("/system/apps/"))
        && !path.contains("..");
    // Programs the user built or downloaded run from their home. Location
    // confers no authority: the child holds only what the parent grants.
    let user_program = path.starts_with("/home/") && !path.contains("..");
    if !package_program && !rice_desktop && !user_program {
        return Err("init: executable outside authorized package namespace");
    }
    if let Some(agent) = crate::process::current_agent() {
        if !agent.permits_program(path) {
            return Err("init: denied by the agent's grants");
        }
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
            crate::objects::Rights::from_bits(
                if request.flags & SPAWN_FLAG_FILESYSTEM_WRITE != 0 {
                    crate::fs_service::ROOT_NAMESPACE_RIGHTS
                } else {
                    crate::fs_service::ROOT_OPEN_RIGHT | crate::fs_service::ROOT_LIST_RIGHT
                },
            ),
            crate::objects::TYPE_ID_ROOT_NAMESPACE,
        )?;
    }
    if request.flags & SPAWN_FLAG_TRACE != 0 && request.flags & SPAWN_FLAG_ARK == 0 {
        return Err("init: trace grant requires the ark grant");
    }
    if request.flags & SPAWN_FLAG_ARK != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.ark_capability)
            .ok_or("init: invalid ark capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(ark_rights(request.flags)),
            crate::objects::TYPE_ID_ARK_BROKER,
        )?;
    }
    if request.flags & SPAWN_FLAG_NETWORK == 0 && request.network_capability != 0
        || request.flags & SPAWN_FLAG_NETWORK != 0 && request.network_capability == 0
    {
        return Err("init: invalid spawn request");
    }
    if request.flags & SPAWN_FLAG_NETWORK != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.network_capability)
            .ok_or("init: invalid network capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(crate::net::NETWORK_RIGHTS),
            crate::objects::TYPE_ID_NETWORK_STACK,
        )?;
    }
    if (request.flags & SPAWN_FLAG_TOPICS != 0) != (request.topic_capability != 0) {
        return Err("init: invalid spawn request");
    }
    if request.flags & SPAWN_FLAG_TOPICS != 0 {
        let token = crate::objects::CapabilityToken::from_raw(request.topic_capability)
            .ok_or("init: invalid topic capability")?;
        crate::process::authorize_owned_capability(
            parent,
            token,
            crate::objects::Rights::from_bits(crate::topic::SPACE_RIGHTS),
            crate::objects::TYPE_ID_TOPIC_SPACE,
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
    crate::process::inherit_identity(
        parent,
        created.process,
        request.flags & SPAWN_FLAG_LEASE != 0,
    );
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
            crate::objects::Rights::from_bits(
                if request.flags & SPAWN_FLAG_FILESYSTEM_WRITE != 0 {
                    crate::fs_service::ROOT_NAMESPACE_RIGHTS
                } else {
                    crate::fs_service::ROOT_OPEN_RIGHT | crate::fs_service::ROOT_LIST_RIGHT
                },
            ),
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
    let launcher = if request.flags & SPAWN_FLAG_LAUNCHER != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(PROCESS_SPAWN_RIGHT | PROCESS_WAIT_RIGHT),
            authority(),
        )?
        .raw()
    } else {
        0
    };
    let ark = if request.flags & SPAWN_FLAG_ARK != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(ark_rights(request.flags)),
            crate::ark::authority(),
        )?
        .raw()
    } else {
        0
    };
    // The parent receives a capability naming exactly this child. Terminating
    // or inspecting it later is ordinary capability use, not a pid lookup
    // with an ambient "parents may do anything" rule.
    let control = crate::process::issue_object_capability(
        parent,
        crate::objects::Rights::from_bits(
            PROCESS_CONTROL_TERMINATE_RIGHT | PROCESS_CONTROL_INSPECT_RIGHT,
        ),
        crate::process::control_authority(created.process)?,
    )?;
    let parent_pid = crate::process::pid_of(parent).unwrap_or(0);
    let mut bootstrap = AppBootstrap::new(&created, parent_pid);
    bootstrap.stdin_capability = stdin;
    bootstrap.stdout_capability = stdout_write.raw();
    bootstrap.gpu_capability = gpu;
    bootstrap.filesystem_capability = filesystem;
    bootstrap.input_capability = input;
    bootstrap.launcher_capability = launcher;
    bootstrap.ark_capability = ark;
    bootstrap.network_capability = if request.flags & SPAWN_FLAG_NETWORK != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::net::NETWORK_RIGHTS),
            crate::net::authority(),
        )?
        .raw()
    } else {
        0
    };
    bootstrap.topic_capability = if request.flags & SPAWN_FLAG_TOPICS != 0 {
        crate::process::issue_object_capability(
            created.process,
            crate::objects::Rights::from_bits(crate::topic::SPACE_RIGHTS),
            crate::topic::space_authority(),
        )?
        .raw()
    } else {
        0
    };
    let ext_length = request.ext_length as usize;
    bootstrap.ext[..ext_length].copy_from_slice(&request.ext[..ext_length]);
    bootstrap.ext_length = ext_length as u32;
    let bytes = bootstrap.as_bytes();
    let loaded = crate::loader::load_elf(created, &image, 64, bytes)?;
    let spawned = crate::loader::spawn(loaded, 64)?;
    crate::sysinfo::note_spawn(
        spawned.created.pid,
        parent_pid,
        path.rsplit('/').next().unwrap_or(path),
    );
    request.pid = spawned.created.pid;
    request.result = 0;
    request.stdout_capability = stdout_read.raw();
    request.control_capability = control.raw();
    crate::serial_log!(
        "init: spawned {} as pid={} tid={} parent={}",
        path,
        spawned.created.pid,
        spawned.tid,
        parent.as_u64()
    );
    Ok(())
}

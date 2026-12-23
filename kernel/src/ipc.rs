//! IPC object registry and capability issuance.

use crate::objects::{
    AuthorityRecord, CapabilityToken, ChunkedObjectArena, EmuruHandle, IpcError, PipeObject,
    PolicyId, Rights, TypedHandle,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;

pub const PIPE_READ_OPERATION: u8 = 1;
pub const PIPE_WRITE_OPERATION: u8 = 2;
/// Blocks until the pipe is readable (data, or its writer gone) or a timeout.
pub const PIPE_WAIT_OPERATION: u8 = 3;

/// Parks the caller until this pipe has data or lost its writer.
///
/// # Safety
/// `ctx_ptr` is the live syscall frame.
pub unsafe fn wait(ctx_ptr: *mut crate::objects::CpuContext, handle: EmuruHandle, timeout_us: u64) {
    let Ok(pin) = pin(handle) else {
        (*ctx_ptr).rax = 1;
        return;
    };
    let pipe = pin.object();
    crate::sleep::block_unless(ctx_ptr, &pipe.wake, timeout_us, || pipe.readable());
}

pub fn readable(handle: EmuruHandle) -> Result<bool, IpcError> {
    Ok(pin(handle)?.object().readable())
}
pub const PIPE_READ_RIGHT: u64 = 1 << 0;
pub const PIPE_WRITE_RIGHT: u64 = 1 << 1;
pub const PIPE_TRANSFER_RIGHT: u64 = 1 << 2;
pub const DEFAULT_PIPE_BYTES: usize = 16 * 1024;

static PIPES: IrqSafeSpinlock<Option<ChunkedObjectArena<PipeObject>>> = IrqSafeSpinlock::new(None);
static PIPE_AUTHORITIES: IrqSafeSpinlock<Option<BTreeMap<u64, &'static AuthorityRecord>>> =
    IrqSafeSpinlock::new(None);

pub fn init() {
    let mut pipes = PIPES.lock();
    if pipes.is_none() {
        *pipes = Some(ChunkedObjectArena::new(128));
    }
    drop(pipes);
    let mut authorities = PIPE_AUTHORITIES.lock();
    if authorities.is_none() {
        *authorities = Some(BTreeMap::new());
    }
}

pub unsafe fn create_for_processes(
    reader: TypedHandle<crate::objects::ProcessObject>,
    writer: TypedHandle<crate::objects::ProcessObject>,
) -> Result<(CapabilityToken, CapabilityToken), &'static str> {
    init();
    let handle = PIPES
        .lock()
        .as_mut()
        .unwrap()
        .allocate(PipeObject::new(DEFAULT_PIPE_BYTES).map_err(|_| "ipc: invalid pipe")?)
        .ok_or("ipc: pipe arena exhausted")?;
    let policy = PolicyId::new(0x5049_5045_4155_5448).unwrap();
    let authority: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(handle.as_raw(), policy, 1)
            .map_err(|_| "ipc: authority creation failed")?,
    ));
    PIPE_AUTHORITIES
        .lock()
        .as_mut()
        .unwrap()
        .insert(handle.as_u64(), authority);
    let read = crate::process::issue_object_capability(
        reader,
        Rights::from_bits(PIPE_READ_RIGHT | PIPE_TRANSFER_RIGHT),
        authority,
    )?;
    let write = crate::process::issue_object_capability(
        writer,
        Rights::from_bits(PIPE_WRITE_RIGHT),
        authority,
    )?;
    Ok((read, write))
}

/// Transfers a read endpoint from one process to another. The source must
/// explicitly hold both read and transfer rights; the recipient receives read
/// only, so capability transfer cannot amplify authority.
pub unsafe fn transfer_reader(
    source: TypedHandle<crate::objects::ProcessObject>,
    source_token: CapabilityToken,
    recipient: TypedHandle<crate::objects::ProcessObject>,
) -> Result<CapabilityToken, &'static str> {
    let grant = crate::process::authorize_owned_capability(
        source,
        source_token,
        Rights::from_bits(PIPE_READ_RIGHT | PIPE_TRANSFER_RIGHT),
        crate::objects::TYPE_ID_PIPE,
    )?;
    let authority = PIPE_AUTHORITIES
        .lock()
        .as_ref()
        .and_then(|authorities| authorities.get(&grant.object.as_u64()).copied())
        .ok_or("ipc: pipe authority disappeared")?;
    let transferred = crate::process::issue_object_capability(
        recipient,
        Rights::from_bits(PIPE_READ_RIGHT),
        authority,
    )?;
    let pipes = PIPES.lock();
    pipes
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(grant.object)))
        .ok_or("ipc: pipe disappeared during transfer")?
        .add_reader();
    Ok(transferred)
}

/// Releases the endpoint represented by one closing capability and reclaims
/// the bounded buffer when the last reader and writer are both gone.
pub fn release_capability(handle: EmuruHandle, rights: Rights) {
    let mut pipes = PIPES.lock();
    let Some(arena) = pipes.as_mut() else {
        return;
    };
    let typed = TypedHandle::from_raw_handle(handle);
    let reclaim = if let Some(pipe) = arena.get(typed) {
        pipe.close_rights(rights);
        // A reader waiting on a closed writer sees the end of the stream.
        pipe.wake.wake_all();
        pipe.reclaimable()
    } else {
        false
    };
    if reclaim {
        let _ = arena.free(typed);
    }
}

struct PipePin(*const PipeObject);

impl PipePin {
    fn object(&self) -> &PipeObject {
        unsafe { &*self.0 }
    }
}

impl Drop for PipePin {
    fn drop(&mut self) {
        unsafe { (*self.0).unpin() };
    }
}

fn pin(handle: EmuruHandle) -> Result<PipePin, IpcError> {
    let pipes = PIPES.lock();
    let pipe = pipes
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(handle)))
        .ok_or(IpcError::Closed)?;
    pipe.pin_locked();
    Ok(PipePin(pipe as *const PipeObject))
}

pub fn read(handle: EmuruHandle, output: &mut [u8]) -> Result<usize, IpcError> {
    pin(handle)?.object().read(output)
}

pub fn write(handle: EmuruHandle, input: &[u8]) -> Result<usize, IpcError> {
    let pin = pin(handle)?;
    let written = pin.object().write(input);
    if matches!(written, Ok(n) if n > 0) && pin.object().wake.has_waiters() {
        pin.object().wake.wake_all();
    }
    written
}

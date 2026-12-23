//! Capability-backed wait-set registry and operations.

use crate::objects::{
    AuthorityRecord, CapabilityToken, ChunkedObjectArena, EmuruHandle, PolicyId, Rights,
    TypedHandle, WaitSetObject,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;

pub const WAIT_OPERATION: u8 = 1;
pub const POLL_OPERATION: u8 = 2;
pub const SIGNAL_OPERATION: u8 = 3;
pub const WAIT_RIGHT: u64 = 1 << 0;
pub const SIGNAL_RIGHT: u64 = 1 << 1;

static WAIT_SETS: IrqSafeSpinlock<Option<ChunkedObjectArena<WaitSetObject>>> =
    IrqSafeSpinlock::new(None);
static AUTHORITIES: IrqSafeSpinlock<Option<BTreeMap<u64, &'static AuthorityRecord>>> =
    IrqSafeSpinlock::new(None);

fn init() {
    let mut sets = WAIT_SETS.lock();
    if sets.is_none() {
        *sets = Some(ChunkedObjectArena::new(64));
    }
    drop(sets);
    let mut authorities = AUTHORITIES.lock();
    if authorities.is_none() {
        *authorities = Some(BTreeMap::new());
    }
}

pub unsafe fn create_for_process(
    process: TypedHandle<crate::objects::ProcessObject>,
) -> Result<CapabilityToken, &'static str> {
    init();
    let handle = WAIT_SETS
        .lock()
        .as_mut()
        .unwrap()
        .allocate(WaitSetObject::new())
        .ok_or("waitset: arena exhausted")?;
    let authority: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(
            handle.as_raw(),
            PolicyId::new(0x5741_4954_5345_5421).unwrap(),
            1,
        )
        .map_err(|_| "waitset: authority creation failed")?,
    ));
    AUTHORITIES
        .lock()
        .as_mut()
        .unwrap()
        .insert(handle.as_u64(), authority);
    crate::process::issue_object_capability(
        process,
        Rights::from_bits(WAIT_RIGHT | SIGNAL_RIGHT),
        authority,
    )
}

fn with_waitset<R>(handle: EmuruHandle, f: impl FnOnce(&WaitSetObject) -> R) -> Option<R> {
    let arena = WAIT_SETS.lock();
    let object = arena.as_ref()?.get(TypedHandle::from_raw_handle(handle))? as *const WaitSetObject;
    // ChunkedObjectArena never moves live objects and wait sets are not yet
    // reclaimed, so operations must not retain this reference after the call.
    drop(arena);
    Some(f(unsafe { &*object }))
}

pub fn poll(handle: EmuruHandle, mask: u64, consume: bool) -> Option<u64> {
    with_waitset(handle, |waitset| waitset.poll(mask, consume))
}

pub fn signal(handle: EmuruHandle, bits: u64) -> Option<u64> {
    with_waitset(handle, |waitset| waitset.signal(bits))
}

pub unsafe fn park(
    handle: EmuruHandle,
    mask: u64,
    ctx_ptr: *mut crate::objects::CpuContext,
) -> Option<bool> {
    with_waitset(handle, |waitset| waitset.park_current(mask, ctx_ptr))
}

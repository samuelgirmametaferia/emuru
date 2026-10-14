//! The `ark` authority broker.
//!
//! Ark is not ambient superuser mode. Possessing its capability permits a
//! process to ask the kernel for a named operation; the broker still evaluates
//! and either performs or denies that exact operation against the caller's
//! *session principal* (a human, an agent or the system) and its explicit
//! policies. No principal, the system included, outranks another: authority
//! comes from specific grants and guards, never from a hierarchy. See
//! docs/ark.md.
//!
//! Requests are typed (version 2): a 24-byte header naming the operation and
//! three length-prefixed string arguments. The reply overwrites the buffer:
//! `i32 status, u32 length, text`.

pub mod broker;
pub mod crypto;
pub mod identity;

use crate::objects::{AuthorityRecord, EmuruHandle, PolicyId, TYPE_ID_ARK_BROKER};
use alloc::boxed::Box;
use core::sync::atomic::{AtomicPtr, Ordering};

pub const ARK_REQUEST_OPERATION: u8 = 1;
pub const ARK_REQUEST_RIGHT: u64 = 1;
pub const TRACE_READ_RIGHT: u64 = 1 << 1;
pub const TRACE_MARK_RIGHT: u64 = 1 << 2;
pub const MAX_ARK_BUFFER: usize = 8192;
static ARK_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

pub fn authority() -> &'static AuthorityRecord {
    let existing = ARK_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_ARK_BROKER, 1);
    let policy = PolicyId::new(0x454d_5552_5541_524b).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match ARK_AUTHORITY.compare_exchange(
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


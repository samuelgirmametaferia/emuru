//! Topics: how the parts of a robot talk, and where authority over motion is
//! enforced.
//!
//! A topic is a named ring of fixed-size records in shared memory. There are
//! two kinds, because sensing and acting need different guarantees:
//!
//! * **Streams** (camera frames, joint states) have one publisher, which maps
//!   the ring writable; subscribers map it read-only. Authority is checked
//!   once, when the mapping is made, and the page tables hold it from then
//!   on. A message costs a few memory writes and no system call, whatever its
//!   size: the reader looks at the publisher's bytes in place.
//! * **Commands** (joint targets, wheel speeds) are never writable from user
//!   space. Every command enters the kernel, which holds it inside the
//!   [`Envelope`] of the device *and* of the publisher's grant: position
//!   limits, slew rate, command rate. A command also takes a lease. When the
//!   holder stops talking, exits, crashes or is revoked, the kernel itself
//!   publishes a hold record. No cooperation from the holder is needed.
//!
//! People outrank agents on commands: a person's publish takes the actuator
//! from an agent at once, and an agent can never take it from anybody whose
//! lease is live.
//!
//! Ring layout (mirrored in `<emuru/topic.h>`): one header page, then `slots`
//! records of `stride` bytes. Record `n` (from 1) lives in slot `(n-1) %
//! slots`; its `sequence` is `n` once complete and 0 while being written, so
//! a reader can tell that a slot was overwritten under it.

use crate::agent::{Agent, Envelope, Mode, MAX_AXES};
use crate::objects::{
    AuthorityRecord, CapabilityToken, EmuruHandle, PolicyId, Rights, TYPE_ID_TOPIC,
    TYPE_ID_TOPIC_SPACE,
};
use crate::sleep::EventQueue;
use crate::sync::IrqSafeSpinlock;
use crate::usr::{self, SharedBuffer, ERR_AGAIN, ERR_INVALID, ERR_NOENT, ERR_NOMEM, ERR_PERM};
use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;
use core::sync::atomic::{AtomicPtr, AtomicU32, AtomicU64, Ordering};

pub const OP_OPEN: u8 = 1;
pub const OP_PUBLISH: u8 = 2;
pub const OP_WAIT: u8 = 3;
pub const OP_WAKE: u8 = 4;
pub const OP_LIST: u8 = 5;

pub const SUBSCRIBE_RIGHT: u64 = 1 << 0;
pub const PUBLISH_RIGHT: u64 = 1 << 1;
pub const SPACE_RIGHTS: u64 = SUBSCRIBE_RIGHT | PUBLISH_RIGHT;

/// Open modes.
const MODE_SUBSCRIBE: u32 = 1;
const MODE_PUBLISH: u32 = 2;
/// Make the topic if it does not exist (the device side of a command topic,
/// or the publisher of a stream).
const MODE_CREATE: u32 = 4;

const KIND_STREAM: u32 = 1;
const KIND_COMMAND: u32 = 2;

pub const RECORD_HOLD: u32 = 1;
pub const RECORD_CLAMPED: u32 = 2;

const MAGIC: u32 = 0x4349_5054; // "TPIC"
const HEADER_BYTES: u64 = 4096;
const SLOT_HEADER: u32 = 32;
const MAX_TOPICS: usize = 128;
const MAX_TOPIC_BYTES: u64 = 64 << 20;
/// A holder that pauses may not bank slew: at most this much time counts.
const MAX_SLEW_US: u64 = 100_000;
const DEFAULT_LEASE_US: u64 = 250_000;
const ERR_BUSY: u64 = (-16i64) as u64;
const ERR_EXISTS: u64 = (-17i64) as u64;

#[repr(C)]
struct Header {
    magic: u32,
    version: u32,
    kind: u32,
    slots: u32,
    stride: u32,
    message_bytes: u32,
    axes: u32,
    data_offset: u32,
    _pad: [u32; 8],
    /// Records published so far.
    head: AtomicU64,
    /// Nonzero when somebody may be asleep here; a stream publisher then calls
    /// `wake`.
    waiters: AtomicU32,
    _reserved: u32,
}

#[repr(C)]
struct Slot {
    sequence: AtomicU64,
    stamp: u64,
    publisher: u64,
    length: u32,
    flags: u32,
}

struct Mapping {
    pid: u64,
    space: crate::objects::TypedHandle<crate::objects::AddressSpaceObject>,
    address: u64,
    publisher: bool,
    agent: Option<&'static Agent>,
    /// Device limits ∩ grant limits, computed once at open.
    envelope: Envelope,
    mode: Mode,
}

struct State {
    mappings: Vec<Mapping>,
    /// Who may move the actuator until `lease_until`.
    holder: u64,
    holder_agent: u64,
    holder_is_agent: bool,
    last: [i64; MAX_AXES],
    last_us: u64,
}

pub struct Topic {
    id: u32,
    name: String,
    kind: u32,
    message_bytes: u32,
    slots: u32,
    stride: u32,
    axes: u32,
    buffer: SharedBuffer,
    header: *mut Header,
    device: Envelope,
    authority: AuthorityRecord,
    wake: EventQueue,
    lease_until: AtomicU64,
    state: IrqSafeSpinlock<State>,
}

unsafe impl Send for Topic {}
unsafe impl Sync for Topic {}

/// Topics are never freed: they are bounded, small in number, and a name that
/// stays put is what lets a crashed node come back to the same ring.
static TOPICS: IrqSafeSpinlock<Vec<&'static Topic>> = IrqSafeSpinlock::new(Vec::new());
/// Lock-free index for the publish path.
static TABLE: [AtomicPtr<Topic>; MAX_TOPICS] =
    [const { AtomicPtr::new(core::ptr::null_mut()) }; MAX_TOPICS];
static NEXT_LEASE: AtomicU64 = AtomicU64::new(u64::MAX);
static SPACE: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

pub fn space_authority() -> &'static AuthorityRecord {
    let existing = SPACE.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_TOPIC_SPACE, 1);
    let fresh = Box::into_raw(Box::new(
        AuthorityRecord::new(object, PolicyId::new(0x544f_5049_4353).unwrap(), 1).unwrap(),
    ));
    match SPACE.compare_exchange(
        core::ptr::null_mut(),
        fresh,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*fresh },
        Err(winner) => unsafe {
            drop(Box::from_raw(fresh));
            &*winner
        },
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct OpenRequest {
    version: u32,
    mode: u32,
    kind: u32,
    message_bytes: u32,
    slots: u32,
    axes: u32,
    lease_us: u64,
    min_interval_us: u64,
    min: [i64; MAX_AXES],
    max: [i64; MAX_AXES],
    rate: [i64; MAX_AXES],
    /// Where the actuator is now: the first command slews from here.
    initial: [i64; MAX_AXES],
    name: [u8; 64],
    // Filled in by the kernel.
    token: u64,
    address: u64,
    bytes: u64,
    stride: u32,
    shadow: u32,
}

impl Topic {
    fn header(&self) -> &Header {
        unsafe { &*self.header }
    }

    fn slot(&self, number: u64) -> *mut Slot {
        let offset = HEADER_BYTES + (number - 1) % self.slots as u64 * self.stride as u64;
        self.buffer
            .kernel_ptr(offset)
            .map_or(core::ptr::null_mut(), |(pointer, _)| pointer as *mut Slot)
    }

    /// Appends a command record. The caller holds the state lock, so there is
    /// one writer; readers are lock-free.
    unsafe fn append(&self, publisher: u64, axes: &[i64], flags: u32) {
        let number = self.header().head.load(Ordering::Relaxed) + 1;
        let slot = self.slot(number);
        if slot.is_null() {
            return;
        }
        (*slot).sequence.store(0, Ordering::Relaxed);
        core::sync::atomic::fence(Ordering::Release);
        (*slot).stamp = crate::scheduler::executor::read_tsc();
        (*slot).publisher = publisher;
        (*slot).length = self.message_bytes;
        (*slot).flags = flags;
        let data = (slot as *mut u8).add(SLOT_HEADER as usize) as *mut i64;
        for (axis, value) in axes.iter().enumerate() {
            core::ptr::write(data.add(axis), *value);
        }
        (*slot).sequence.store(number, Ordering::Release);
        self.header().head.store(number, Ordering::Release);
    }

    fn signal(&self) {
        self.header().waiters.store(0, Ordering::SeqCst);
        if self.wake.has_waiters() {
            self.wake.wake_all();
        }
    }

    /// Ends the current hold and tells the device to stay where it is.
    /// Returns whether anybody was holding.
    fn hold(&self, state: &mut State) -> bool {
        if state.holder == 0 {
            return false;
        }
        state.holder = 0;
        state.holder_agent = 0;
        self.lease_until.store(u64::MAX, Ordering::Release);
        let last = state.last;
        unsafe { self.append(0, &last[..self.axes as usize], RECORD_HOLD) };
        true
    }

    /// One command. `Ok(1)` means it was brought inside the envelope.
    fn command(&self, pid: u64, wanted: &[i64]) -> Result<u64, u64> {
        let now = crate::sleep::now_us();
        let mut state = self.state.lock();
        let Some(index) = state
            .mappings
            .iter()
            .position(|m| m.pid == pid && m.publisher)
        else {
            return Err(ERR_PERM);
        };
        let (agent, envelope, mode) = {
            let m = &state.mappings[index];
            (m.agent, m.envelope, m.mode)
        };
        // Checked under the topic lock: once `agent::end` has flipped the
        // state and passed through here, nothing more can be accepted.
        if agent.is_some_and(|a| !a.active()) {
            return Err(ERR_PERM);
        }
        let live = state.holder != 0 && self.lease_until.load(Ordering::Acquire) > now;
        if live && state.holder != pid && (agent.is_some() || !state.holder_is_agent) {
            return Err(ERR_BUSY);
        }
        let since = now.saturating_sub(state.last_us);
        if state.holder == pid && since < envelope.min_interval_us {
            return Err(ERR_AGAIN);
        }
        let slew_us = since.min(MAX_SLEW_US) as i128;
        let mut accepted = [0i64; MAX_AXES];
        let mut outside = false;
        for (axis, &want) in wanted.iter().enumerate() {
            let last = state.last[axis];
            let step =
                (envelope.rate[axis] as i128 * slew_us / 1_000_000).min(i64::MAX as i128) as i64;
            // Position first, then slew: coming back into range from outside
            // is still not allowed to jump.
            let value = want
                .clamp(envelope.min[axis], envelope.max[axis])
                .clamp(last.saturating_sub(step), last.saturating_add(step));
            outside |= value != want;
            accepted[axis] = value;
        }
        if outside && mode == Mode::Refuse {
            drop(state);
            if let Some(agent) = agent {
                if agent.refused.fetch_add(1, Ordering::Relaxed) == 0 {
                    crate::ark::identity::audit(
                        agent.id,
                        pid,
                        false,
                        &alloc::format!("command outside envelope {}", self.name),
                    );
                }
            }
            return Err(ERR_PERM);
        }
        let lease = if envelope.lease_us == 0 {
            DEFAULT_LEASE_US
        } else {
            envelope.lease_us
        };
        state.holder = pid;
        state.holder_is_agent = agent.is_some();
        state.holder_agent = agent.map_or(0, |a| a.id);
        state.last = accepted;
        state.last_us = now;
        self.lease_until.store(now + lease, Ordering::Release);
        let publisher = agent.map_or(pid, |a| a.id);
        unsafe {
            self.append(
                publisher,
                &accepted[..wanted.len()],
                if outside { RECORD_CLAMPED } else { 0 },
            )
        };
        drop(state);
        NEXT_LEASE.fetch_min(now + lease, Ordering::AcqRel);
        if let Some(agent) = agent {
            agent.commands.fetch_add(1, Ordering::Relaxed);
            if outside && agent.clamped.fetch_add(1, Ordering::Relaxed) == 0 {
                crate::ark::identity::audit(
                    agent.id,
                    pid,
                    true,
                    &alloc::format!("command clamped {}", self.name),
                );
            }
        }
        self.signal();
        Ok(outside as u64)
    }
}

fn valid_name(name: &str) -> bool {
    name.len() > 1
        && name.starts_with('/')
        && !name.ends_with('/')
        && name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'/' | b'_' | b'-' | b'.'))
}

fn find(name: &str) -> Option<&'static Topic> {
    TOPICS.lock().iter().copied().find(|t| t.name == name)
}

fn build(name: &str, request: &OpenRequest) -> Result<&'static Topic, u64> {
    let command = request.kind == KIND_COMMAND;
    let axes = if command { request.axes } else { 0 };
    let message_bytes = if command {
        axes * 8
    } else {
        request.message_bytes
    };
    if !command && request.kind != KIND_STREAM
        || command && (axes == 0 || axes as usize > MAX_AXES)
        || message_bytes == 0
        || message_bytes > 16 << 20
        || request.slots < 2
        || request.slots > 4096
        || command
            && (0..axes as usize).any(|a| request.min[a] > request.max[a] || request.rate[a] < 0)
    {
        return Err(ERR_INVALID);
    }
    // Command slots are a power of two in size so that none straddles a page
    // the kernel reaches through a different physical extent.
    let stride = if command {
        (SLOT_HEADER + message_bytes).next_power_of_two()
    } else {
        (SLOT_HEADER + message_bytes + 63) & !63
    };
    let bytes = HEADER_BYTES + stride as u64 * request.slots as u64;
    if bytes > MAX_TOPIC_BYTES {
        return Err(ERR_NOMEM);
    }
    let buffer = SharedBuffer::allocate(None, bytes, true)?;
    let header = buffer.kernel_ptr(0).ok_or(ERR_NOMEM)?.0 as *mut Header;
    unsafe {
        (*header).magic = MAGIC;
        (*header).version = 1;
        (*header).kind = request.kind;
        (*header).slots = request.slots;
        (*header).stride = stride;
        (*header).message_bytes = message_bytes;
        (*header).axes = axes;
        (*header).data_offset = HEADER_BYTES as u32;
    }
    let mut topics = TOPICS.lock();
    if topics.iter().any(|t| t.name == name) {
        return Err(ERR_EXISTS);
    }
    if topics.len() >= MAX_TOPICS {
        return Err(ERR_NOMEM);
    }
    let id = topics.len() as u32;
    let topic: &'static Topic = Box::leak(Box::new(Topic {
        id,
        name: String::from(name),
        kind: request.kind,
        message_bytes,
        slots: request.slots,
        stride,
        axes,
        buffer,
        header,
        device: Envelope {
            min: request.min,
            max: request.max,
            rate: request.rate,
            min_interval_us: request.min_interval_us,
            lease_us: request.lease_us,
        },
        authority: AuthorityRecord::new(
            EmuruHandle::new(id, TYPE_ID_TOPIC, 1),
            PolicyId::new(0x544f_5049_43).unwrap(),
            1,
        )
        .map_err(|_| ERR_INVALID)?,
        wake: EventQueue::new(),
        lease_until: AtomicU64::new(u64::MAX),
        state: IrqSafeSpinlock::new(State {
            mappings: Vec::with_capacity(8),
            holder: 0,
            holder_agent: 0,
            holder_is_agent: false,
            last: request.initial,
            last_us: 0,
        }),
    }));
    topics.push(topic);
    TABLE[id as usize].store(topic as *const Topic as *mut Topic, Ordering::Release);
    Ok(topic)
}

fn open(space_rights: Rights, address: u64, length: u64) -> Result<u64, u64> {
    let mut request: OpenRequest = usr::read_struct(address, length)?;
    let caller = usr::caller().ok_or(ERR_PERM)?;
    let process = crate::process::current_handle().ok_or(ERR_PERM)?;
    let publish = request.mode & MODE_PUBLISH != 0;
    let subscribe = request.mode & MODE_SUBSCRIBE != 0;
    let create = request.mode & MODE_CREATE != 0;
    if request.version != 1 || publish == subscribe || request.mode & !7 != 0 {
        return Err(ERR_INVALID);
    }
    let needed = if publish {
        PUBLISH_RIGHT
    } else {
        SUBSCRIBE_RIGHT
    };
    if !space_rights.contains(Rights::from_bits(needed)) {
        return Err(ERR_PERM);
    }
    let end = request
        .name
        .iter()
        .position(|b| *b == 0)
        .ok_or(ERR_INVALID)?;
    let name = core::str::from_utf8(&request.name[..end]).map_err(|_| ERR_INVALID)?;
    if !valid_name(name) {
        return Err(ERR_INVALID);
    }
    let agent = crate::process::current_agent();
    let mut mode = Mode::Clamp;
    let mut limits = Envelope::OPEN;
    if let Some(agent) = agent {
        let grant = agent.topic_grant(name, publish).ok_or(ERR_PERM)?;
        mode = grant.mode;
        limits = grant.envelope;
        // Declaring a device is a statement about hardware limits; an agent
        // does not get to make it.
        if create && request.kind == KIND_COMMAND {
            return Err(ERR_PERM);
        }
    }
    let mut topic = match find(name) {
        Some(topic) => topic,
        None if create => build(name, &request)?,
        None => return Err(ERR_NOENT),
    };
    if create
        && (topic.kind != request.kind
            || topic.slots != request.slots
            || topic.kind == KIND_STREAM && topic.message_bytes != request.message_bytes
            || topic.kind == KIND_COMMAND && topic.axes != request.axes)
    {
        return Err(ERR_EXISTS);
    }
    let shadow = publish && mode == Mode::Shadow && topic.kind == KIND_COMMAND;
    if shadow {
        let rehearsal = alloc::format!("{}.shadow", name);
        topic = match find(&rehearsal) {
            Some(topic) => topic,
            None => {
                let copy = OpenRequest {
                    kind: KIND_COMMAND,
                    slots: topic.slots,
                    axes: topic.axes,
                    lease_us: topic.device.lease_us,
                    min_interval_us: topic.device.min_interval_us,
                    min: topic.device.min,
                    max: topic.device.max,
                    rate: topic.device.rate,
                    initial: topic.state.lock().last,
                    ..request
                };
                build(&rehearsal, &copy)?
            }
        };
    }
    let writable = publish && topic.kind == KIND_STREAM;
    let envelope = topic.device.intersect(&limits);
    // The grant and the device have no position in common.
    if (0..topic.axes as usize).any(|axis| envelope.min[axis] > envelope.max[axis]) {
        return Err(ERR_PERM);
    }
    {
        let state = topic.state.lock();
        if state
            .mappings
            .iter()
            .any(|m| m.pid == caller.pid && m.publisher == publish)
        {
            return Err(ERR_EXISTS);
        }
        if writable && state.mappings.iter().any(|m| m.publisher) {
            return Err(ERR_BUSY);
        }
    }
    let at = topic.buffer.map_into(caller, writable)?;
    let refuse = |error| {
        usr::unmap_from(caller.address_space, at);
        Err(error)
    };
    let issued = unsafe {
        crate::process::issue_object_capability(
            process,
            Rights::from_bits(needed),
            &topic.authority,
        )
    };
    let Ok(token) = issued else {
        return refuse(ERR_NOMEM);
    };
    {
        let mut state = topic.state.lock();
        if writable && state.mappings.iter().any(|m| m.publisher) {
            drop(state);
            let _ = crate::process::close_capability(process, token);
            return refuse(ERR_BUSY);
        }
        state.mappings.push(Mapping {
            pid: caller.pid,
            space: caller.address_space,
            address: at,
            publisher: publish,
            agent,
            envelope,
            mode,
        });
    }
    request.kind = topic.kind;
    request.message_bytes = topic.message_bytes;
    request.slots = topic.slots;
    request.axes = topic.axes;
    request.stride = topic.stride;
    request.token = token.raw();
    request.address = at;
    request.bytes = topic.buffer.size();
    request.shadow = shadow as u32;
    usr::write_struct(address, &request)?;
    Ok(0)
}

fn by_handle(handle: EmuruHandle) -> Option<&'static Topic> {
    let pointer = TABLE.get(handle.index() as usize)?.load(Ordering::Acquire);
    (!pointer.is_null()).then(|| unsafe { &*pointer })
}

/// # Safety
/// `ctx_ptr` is the live syscall frame.
pub unsafe fn syscall(ctx_ptr: *mut crate::objects::CpuContext) {
    let ctx = &mut *ctx_ptr;
    let operation = ctx.rsi as u8;
    let (object_type, right) = match operation {
        OP_OPEN | OP_LIST => (TYPE_ID_TOPIC_SPACE, SUBSCRIBE_RIGHT),
        OP_PUBLISH | OP_WAKE => (TYPE_ID_TOPIC, PUBLISH_RIGHT),
        OP_WAIT => (TYPE_ID_TOPIC, SUBSCRIBE_RIGHT),
        _ => {
            ctx.rax = ERR_INVALID;
            return;
        }
    };
    let (Some(token), Some(subject)) = (
        CapabilityToken::from_raw(ctx.rdi),
        crate::objects::PrincipalId::new(ctx.r9),
    ) else {
        ctx.rax = ERR_PERM;
        return;
    };
    let (address, length) = (ctx.r10, ctx.r8);
    let mut wanted = [0i64; MAX_AXES];
    let checked = crate::process::with_current_access(|process, space| {
        let grant = process
            .capabilities
            .authorize(crate::objects::AccessRequest {
                token,
                subject,
                required_rights: Rights::from_bits(right),
                expected_object_type: object_type,
                context: process.pid,
            })
            .map_err(|_| ERR_PERM)?;
        if operation == OP_PUBLISH {
            let count = length as usize / 8;
            if length % 8 != 0 || count > MAX_AXES {
                return Err(ERR_INVALID);
            }
            if count != 0 {
                let bytes =
                    core::slice::from_raw_parts_mut(wanted.as_mut_ptr() as *mut u8, count * 8);
                crate::memory::copy_from_user(space, bytes, address).map_err(|_| usr::ERR_FAULT)?;
            }
        }
        Ok((grant.object, process.pid))
    });
    let (object, pid) = match checked {
        Some(Ok(pair)) => pair,
        Some(Err(error)) => {
            ctx.rax = error;
            return;
        }
        None => {
            ctx.rax = ERR_PERM;
            return;
        }
    };
    if operation == OP_OPEN {
        let rights = crate::process::with_current_access(|process, _| {
            process.capabilities.inspect(token).ok().map(|d| d.rights)
        })
        .flatten()
        .unwrap_or(Rights::from_bits(0));
        ctx.rax = open(rights, address, length).unwrap_or_else(|e| e);
        return;
    }
    if operation == OP_LIST {
        ctx.rax = usr::copy_out(address, clip(&describe(), length))
            .map_or_else(|e| e, |()| clip(&describe(), length).len() as u64);
        return;
    }
    let Some(topic) = by_handle(object) else {
        ctx.rax = ERR_NOENT;
        return;
    };
    match operation {
        OP_PUBLISH => {
            let count = length as usize / 8;
            // No values: the holder is done and lets go.
            ctx.rax = if topic.kind == KIND_COMMAND && count == 0 {
                let mut state = topic.state.lock();
                let held = state.holder == pid && topic.hold(&mut state);
                drop(state);
                if held {
                    topic.signal();
                }
                0
            } else if topic.kind != KIND_COMMAND || count != topic.axes as usize {
                ERR_INVALID
            } else {
                topic.command(pid, &wanted[..count]).unwrap_or_else(|e| e)
            };
        }
        OP_WAKE => {
            topic.signal();
            ctx.rax = 0;
        }
        _ => {
            // rdx carries the count the caller has already seen.
            let seen = ctx.rdx;
            if topic.header().head.load(Ordering::Acquire) != seen {
                ctx.rax = 1;
                return;
            }
            // Raised before the check in `ready`, cleared by `signal`: a
            // stream publisher that stores `head` and then sees 0 here knows
            // this reader saw its record.
            topic.header().waiters.store(1, Ordering::SeqCst);
            crate::sleep::block_unless(ctx_ptr, &topic.wake, length, || {
                topic.header().head.load(Ordering::SeqCst) != seen
            });
        }
    }
}

fn clip(text: &str, length: u64) -> &[u8] {
    &text.as_bytes()[..text.len().min(length as usize)]
}

/// Timer hook on every CPU. One load when no lease is close to running out.
pub fn on_tick() {
    let now = crate::sleep::now_us();
    if NEXT_LEASE.load(Ordering::Acquire) > now {
        return;
    }
    let Some(topics) = TOPICS.try_lock() else {
        return;
    };
    // An exchange, not a store: a command that lowers this right now must
    // either be seen in the scan below or lower it again afterwards.
    NEXT_LEASE.swap(u64::MAX, Ordering::SeqCst);
    let mut stopped: Vec<(&'static Topic, u64)> = Vec::new();
    for topic in topics.iter().copied().filter(|t| t.kind == KIND_COMMAND) {
        let until = topic.lease_until.load(Ordering::Acquire);
        if until == u64::MAX {
            continue;
        }
        if until > now {
            NEXT_LEASE.fetch_min(until, Ordering::AcqRel);
            continue;
        }
        let mut state = topic.state.lock();
        if topic.lease_until.load(Ordering::Acquire) <= now {
            let who = if state.holder_is_agent {
                state.holder_agent
            } else {
                state.holder
            };
            if topic.hold(&mut state) {
                stopped.push((topic, who));
            }
        }
    }
    drop(topics);
    for (topic, who) in stopped {
        topic.signal();
        crate::ark::identity::audit(
            who,
            0,
            true,
            &alloc::format!("lease ran out, holding {}", topic.name),
        );
    }
}

/// Stops every actuator an ended agent was holding.
pub fn release_agent(agent: u64) -> usize {
    release_if(|state| state.holder_is_agent && state.holder_agent == agent)
}

/// A dying process lets go at once; its mappings go with its address space.
pub fn release_holder(pid: u64) {
    if NEXT_LEASE.load(Ordering::Acquire) != u64::MAX {
        release_if(|state| state.holder == pid);
    }
}

fn release_if(matches: impl Fn(&State) -> bool) -> usize {
    let mut stopped = 0;
    let count = TOPICS.lock().len();
    for entry in &TABLE[..count] {
        let topic = unsafe { &*entry.load(Ordering::Acquire) };
        if topic.kind != KIND_COMMAND {
            continue;
        }
        let mut state = topic.state.lock();
        if state.holder != 0 && matches(&state) && topic.hold(&mut state) {
            stopped += 1;
            drop(state);
            topic.signal();
        }
    }
    stopped
}

/// Closing the capability unmaps the ring.
pub fn close(object: EmuruHandle, pid: u64, rights: Rights) {
    let Some(topic) = by_handle(object) else {
        return;
    };
    let publisher = rights.contains(Rights::from_bits(PUBLISH_RIGHT));
    let (mapping, held) = {
        let mut state = topic.state.lock();
        let held = publisher && state.holder == pid && topic.hold(&mut state);
        let index = state
            .mappings
            .iter()
            .position(|m| m.pid == pid && m.publisher == publisher);
        (index.map(|i| state.mappings.swap_remove(i)), held)
    };
    if held {
        topic.signal();
    }
    if let Some(mapping) = mapping {
        usr::unmap_from(mapping.space, mapping.address);
    }
}

pub fn release_pid(pid: u64) {
    let count = TOPICS.lock().len();
    for entry in &TABLE[..count] {
        let topic = unsafe { &*entry.load(Ordering::Acquire) };
        for right in [PUBLISH_RIGHT, SUBSCRIBE_RIGHT] {
            close(
                EmuruHandle::new(topic.id, TYPE_ID_TOPIC, 1),
                pid,
                Rights::from_bits(right),
            );
        }
    }
}

/// One line per topic, for `topic list` and agents.
pub fn describe() -> String {
    let count = TOPICS.lock().len();
    let mut out = String::new();
    for entry in &TABLE[..count] {
        let topic = unsafe { &*entry.load(Ordering::Acquire) };
        let state = topic.state.lock();
        let subscribers = state.mappings.iter().filter(|m| !m.publisher).count();
        let publishers = state.mappings.len() - subscribers;
        let holder = if state.holder == 0 {
            String::from("-")
        } else if state.holder_is_agent {
            alloc::format!("{:x}", state.holder_agent)
        } else {
            alloc::format!("pid{}", state.holder)
        };
        drop(state);
        let _ = writeln!(
            out,
            "{}\t{}\t{}\t{}\t{}\t{}\t{}",
            topic.name,
            if topic.kind == KIND_COMMAND {
                "command"
            } else {
                "stream"
            },
            topic.message_bytes,
            topic.header().head.load(Ordering::Relaxed),
            publishers,
            subscribers,
            holder
        );
    }
    out
}

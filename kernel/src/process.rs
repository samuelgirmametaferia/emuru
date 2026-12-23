//! Process runtime built on Emuru's typed object and capability arenas.

use crate::objects::{
    AccessRequest, AddressSpaceObject, AuthorityGrant, AuthorityRecord, CapabilityToken,
    ChunkedObjectArena, EmuruHandle, PolicyId, PrincipalId, ProcessObject, ProcessState, Rights,
    TypedHandle, TYPE_ID_ARK_BROKER, TYPE_ID_CONSOLE, TYPE_ID_DISPLAY_LEASE,
    TYPE_ID_KEYBOARD_INPUT, TYPE_ID_PROCESS_LAUNCHER,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};

pub const CONSOLE_WRITE_OPERATION: u8 = 1;
pub const CONSOLE_WRITE_RIGHT: u64 = 1;
pub const PROCESS_CAPABILITY_CAPACITY: u32 = 64;

const NO_PROCESS: u64 = EmuruHandle::INVALID.as_u64();
static ADDRESS_SPACES: IrqSafeSpinlock<Option<ChunkedObjectArena<AddressSpaceObject>>> =
    IrqSafeSpinlock::new(None);
static PROCESSES: IrqSafeSpinlock<Option<ChunkedObjectArena<ProcessObject>>> =
    IrqSafeSpinlock::new(None);
static PROCESS_INDEX: IrqSafeSpinlock<Option<BTreeMap<u64, TypedHandle<ProcessObject>>>> =
    IrqSafeSpinlock::new(None);
static CURRENT_PROCESS: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(NO_PROCESS) }; crate::scheduler::percpu::MAX_CPUS];
static NEXT_PID: AtomicU64 = AtomicU64::new(1);
static CONSOLE_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());
/// One authority record per live process, minted lazily when a parent first
/// receives a process-control capability. Retired at reap, so stale control
/// tokens fail closed instead of naming a recycled pid.
static CONTROL_AUTHORITIES: IrqSafeSpinlock<Option<BTreeMap<u64, &'static AuthorityRecord>>> =
    IrqSafeSpinlock::new(None);
/// The process that adopts orphans (the first process: init). Zero until set.
static ADOPTER: AtomicU64 = AtomicU64::new(0);
/// Pending terminations. A slot holds a pid; the owning thread exits at its
/// next syscall entry or user-mode timer tick. Bounded and allocation-free.
const KILL_SLOTS: usize = 32;
static KILL_PENDING: [AtomicU64; KILL_SLOTS] = [const { AtomicU64::new(0) }; KILL_SLOTS];
static KILL_COUNT: AtomicU64 = AtomicU64::new(0);
/// Exit status reported for a terminated process (128 + SIGKILL, like a shell).
pub const KILLED_STATUS: u64 = 137;

#[derive(Debug, Clone, Copy)]
pub struct CreatedProcess {
    pub process: TypedHandle<ProcessObject>,
    pub address_space: TypedHandle<AddressSpaceObject>,
    pub principal: PrincipalId,
    pub console: CapabilityToken,
    pub pid: u64,
}

#[derive(Debug, Clone, Copy)]
pub struct SystemShellCapabilities {
    pub display: CapabilityToken,
    pub input: CapabilityToken,
    pub ark: CapabilityToken,
    pub launcher: CapabilityToken,
    pub root_namespace: CapabilityToken,
    pub gpu: CapabilityToken,
    pub waitset: CapabilityToken,
}

pub fn init() {
    let mut addresses = ADDRESS_SPACES.lock();
    if addresses.is_none() {
        *addresses = Some(ChunkedObjectArena::new(32));
    }
    drop(addresses);
    let mut processes = PROCESSES.lock();
    if processes.is_none() {
        *processes = Some(ChunkedObjectArena::new(32));
    }
    drop(processes);
    let mut index = PROCESS_INDEX.lock();
    if index.is_none() {
        *index = Some(BTreeMap::new());
    }
}

fn console_authority() -> &'static AuthorityRecord {
    let existing = CONSOLE_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_CONSOLE, 1);
    let policy = PolicyId::new(0x454d_5552_5543_4f4e).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match CONSOLE_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        leaked,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*leaked },
        Err(winner) => {
            unsafe {
                drop(Box::from_raw(leaked));
            }
            unsafe { &*winner }
        }
    }
}

pub unsafe fn create() -> Result<CreatedProcess, &'static str> {
    init();
    let address_space = AddressSpaceObject::new()?;
    let address_handle = ADDRESS_SPACES
        .lock()
        .as_mut()
        .unwrap()
        .allocate(address_space)
        .ok_or("process: address-space arena exhausted")?;
    let pid = NEXT_PID.fetch_add(1, Ordering::Relaxed);
    let principal = PrincipalId::new(0x1000_0000_0000_0000 | pid)
        .ok_or("process: principal allocation failed")?;
    let process_object = ProcessObject::new(
        pid,
        principal,
        address_handle.as_raw(),
        PROCESS_CAPABILITY_CAPACITY,
    )
    .map_err(|_| "process: capability-space allocation failed")?;
    let process_handle = match PROCESSES.lock().as_mut().unwrap().allocate(process_object) {
        Some(handle) => handle,
        None => {
            let _ = ADDRESS_SPACES.lock().as_mut().unwrap().free(address_handle);
            return Err("process: process arena exhausted");
        }
    };
    PROCESS_INDEX
        .lock()
        .as_mut()
        .unwrap()
        .insert(pid, process_handle);
    let console = {
        let mut processes = PROCESSES.lock();
        let process = processes.as_mut().unwrap().get_mut(process_handle).unwrap();
        process
            .capabilities
            .issue_bootstrap(
                principal,
                Rights::from_bits(CONSOLE_WRITE_RIGHT),
                pid,
                console_authority(),
            )
            .map_err(|_| "process: console capability issuance failed")?
    };
    Ok(CreatedProcess {
        process: process_handle,
        address_space: address_handle,
        principal,
        console,
        pid,
    })
}

pub fn authorize_display(
    process: &ProcessObject,
    token: CapabilityToken,
    subject: PrincipalId,
    operation: u8,
    required_rights: Rights,
) -> Result<(), crate::objects::AccessDenial> {
    if operation != crate::display::DISPLAY_SUBMIT_OPERATION {
        return Err(crate::objects::AccessDenial::WrongContext);
    }
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject,
            required_rights,
            expected_object_type: TYPE_ID_DISPLAY_LEASE,
            context: process.pid,
        })
        .map(|_| ())
}

/// Installs the two capabilities that distinguish the trusted system shell
/// from an ordinary application. They authorize asking, not bypassing the
/// operation-specific checks in the input and ark services.
pub unsafe fn issue_system_shell_capabilities(
    created: CreatedProcess,
) -> Result<SystemShellCapabilities, &'static str> {
    let waitset = crate::waitset::create_for_process(created.process)?;
    let mut processes = PROCESSES.lock();
    let process = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(created.process))
        .ok_or("process: invalid system-shell process")?;
    let input = process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(crate::input::INPUT_READ_RIGHT),
            created.pid,
            crate::input::authority(),
        )
        .map_err(|_| "process: input capability issuance failed")?;
    let ark = process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(
                crate::ark::ARK_REQUEST_RIGHT
                    | crate::ark::TRACE_READ_RIGHT
                    | crate::ark::TRACE_MARK_RIGHT,
            ),
            created.pid,
            crate::ark::authority(),
        )
        .map_err(|_| "process: ark capability issuance failed")?;
    let launcher = process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(crate::init::PROCESS_SPAWN_RIGHT | crate::init::PROCESS_WAIT_RIGHT),
            created.pid,
            crate::init::authority(),
        )
        .map_err(|_| "process: launcher capability issuance failed")?;
    let root_namespace = process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(crate::fs_service::ROOT_NAMESPACE_RIGHTS),
            created.pid,
            crate::fs_service::root_authority(),
        )
        .map_err(|_| "process: root namespace capability issuance failed")?;
    let gpu = process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(crate::gpu::SURFACE_COMPOSITOR_RIGHTS),
            created.pid,
            crate::gpu::adapter_authority(),
        )
        .map_err(|_| "process: GPU capability issuance failed")?;
    process.graphics.store(true, Ordering::Release);
    let display_authority = crate::display::acquire_lease(created.pid)?;
    let display = match process.capabilities.issue_bootstrap(
        created.principal,
        Rights::from_bits(crate::display::DISPLAY_SUBMIT_RIGHT),
        created.pid,
        display_authority,
    ) {
        Ok(token) => token,
        Err(_) => {
            crate::display::release_lease(created.pid);
            return Err("process: display lease capability issuance failed");
        }
    };
    Ok(SystemShellCapabilities {
        display,
        input,
        ark,
        launcher,
        root_namespace,
        gpu,
        waitset,
    })
}

pub fn authorize_input(
    process: &ProcessObject,
    token: CapabilityToken,
    subject: PrincipalId,
    operation: u8,
    required_rights: Rights,
) -> Result<(), crate::objects::AccessDenial> {
    if operation != crate::input::INPUT_READ_OPERATION
        && operation != crate::input::INPUT_EVENT_OPERATION
    {
        return Err(crate::objects::AccessDenial::WrongContext);
    }
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject,
            required_rights,
            expected_object_type: TYPE_ID_KEYBOARD_INPUT,
            context: process.pid,
        })
        .map(|_| ())
}

pub fn authorize_ark(
    process: &ProcessObject,
    token: CapabilityToken,
    subject: PrincipalId,
    operation: u8,
    required_rights: Rights,
) -> Result<(), crate::objects::AccessDenial> {
    if operation != crate::ark::ARK_REQUEST_OPERATION
        && operation != crate::trace::EXPORT_SNAPSHOT
        && operation != crate::trace::EXPORT_MARK_BEGIN
        && operation != crate::trace::EXPORT_MARK_END
        && operation != crate::trace::EXPORT_CPU_COUNT
    {
        return Err(crate::objects::AccessDenial::WrongContext);
    }
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject,
            required_rights,
            expected_object_type: TYPE_ID_ARK_BROKER,
            context: process.pid,
        })
        .map(|_| ())
}

pub fn authorize_process_control(
    process: &ProcessObject,
    token: CapabilityToken,
    subject: PrincipalId,
    operation: u8,
    required_rights: Rights,
) -> Result<(), crate::objects::AccessDenial> {
    if operation != crate::init::PROCESS_SPAWN_OPERATION
        && operation != crate::init::PROCESS_WAIT_OPERATION
        && operation != crate::init::PROCESS_REAP_OPERATION
        && operation != crate::init::PROCESS_PIPE_OPERATION
    {
        return Err(crate::objects::AccessDenial::WrongContext);
    }
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject,
            required_rights,
            expected_object_type: TYPE_ID_PROCESS_LAUNCHER,
            context: process.pid,
        })
        .map(|_| ())
}

pub fn set_current(cpu: usize, process: Option<TypedHandle<ProcessObject>>) {
    if let Some(slot) = CURRENT_PROCESS.get(cpu) {
        // CPU accounting: every switch passes through here, so the time since
        // the previous call on this CPU belongs to the process leaving it.
        let now = crate::scheduler::executor::read_tsc();
        let last = LAST_SWITCH_TSC[cpu].swap(now, Ordering::AcqRel);
        let leaving = slot.swap(
            process.map_or(NO_PROCESS, TypedHandle::as_u64),
            Ordering::AcqRel,
        );
        if last != 0 && leaving != NO_PROCESS {
            charge_cpu(leaving, now.saturating_sub(last));
        }
    }
}

/* ---- CPU time per process ---------------------------------------------------
 * A lock-free table keyed by process handle (index + generation), written
 * from the scheduler's switch path where no arena lock may be taken. A slot
 * reused by a newer process resets. Sized for far more live processes than
 * the system runs; a collision only merges two processes' readings. */
const CPU_SLOTS: usize = 1024;
static LAST_SWITCH_TSC: [AtomicU64; crate::scheduler::percpu::MAX_CPUS] =
    [const { AtomicU64::new(0) }; crate::scheduler::percpu::MAX_CPUS];
static CPU_KEY: [AtomicU64; CPU_SLOTS] = [const { AtomicU64::new(0) }; CPU_SLOTS];
static CPU_CYCLES: [AtomicU64; CPU_SLOTS] = [const { AtomicU64::new(0) }; CPU_SLOTS];

fn cpu_slot(key: u64) -> usize {
    ((key ^ (key >> 29) ^ (key >> 47)) as usize) % CPU_SLOTS
}

fn charge_cpu(key: u64, cycles: u64) {
    let index = cpu_slot(key);
    if CPU_KEY[index].load(Ordering::Acquire) != key {
        CPU_KEY[index].store(key, Ordering::Release);
        CPU_CYCLES[index].store(cycles, Ordering::Release);
    } else {
        CPU_CYCLES[index].fetch_add(cycles, Ordering::AcqRel);
    }
}

/// Microseconds of CPU the process has used so far (all its threads).
pub fn cpu_time_us(pid: u64) -> u64 {
    handle_of_pid(pid).map_or(0, cpu_time_of)
}

fn cpu_time_of(handle: TypedHandle<ProcessObject>) -> u64 {
    let key = handle.as_u64();
    let index = cpu_slot(key);
    let mut cycles = if CPU_KEY[index].load(Ordering::Acquire) == key {
        CPU_CYCLES[index].load(Ordering::Acquire)
    } else {
        0
    };
    // Switches charge the past; a process running right now is owed the time
    // since it was switched in, or a spinning one would look idle.
    let now = crate::scheduler::executor::read_tsc();
    for (slot, since) in CURRENT_PROCESS.iter().zip(&LAST_SWITCH_TSC) {
        if slot.load(Ordering::Acquire) == key {
            cycles += now.saturating_sub(since.load(Ordering::Acquire));
        }
    }
    cycles / crate::scheduler::cycles_per_us().max(1)
}

/// What `pid` holds right now, read from its live capability table (never from
/// what it was granted at spawn: a revoked or dropped capability disappears).
/// Bits match the SPAWN_* flags userspace uses to ask for the same authority.
pub fn held_authority(pid: u64) -> u32 {
    const FILES_READ: u32 = 1 << 3;
    const FILES_WRITE: u32 = 1 << 6;
    let Some(handle) = handle_of_pid(pid) else {
        return 0;
    };
    let processes = PROCESSES.lock();
    let Some(process) = processes.as_ref().and_then(|arena| arena.get(handle)) else {
        return 0;
    };
    let mut held = 0;
    process.capabilities.for_each_active(|capability| {
        let rights = capability.rights.bits();
        held |= match capability.object.type_id() {
            crate::objects::TYPE_ID_GPU_ADAPTER => 1 << 2,
            crate::objects::TYPE_ID_ROOT_NAMESPACE
                if rights & crate::fs_service::ROOT_CREATE_RIGHT != 0 =>
            {
                FILES_READ | FILES_WRITE
            }
            crate::objects::TYPE_ID_ROOT_NAMESPACE => FILES_READ,
            TYPE_ID_KEYBOARD_INPUT => 1 << 4,
            TYPE_ID_PROCESS_LAUNCHER => 1 << 5,
            TYPE_ID_ARK_BROKER if rights & crate::ark::TRACE_READ_RIGHT != 0 => 1 << 7 | 1 << 8,
            TYPE_ID_ARK_BROKER => 1 << 7,
            crate::objects::TYPE_ID_NETWORK_STACK => 1 << 10,
            crate::objects::TYPE_ID_TOPIC_SPACE => 1 << 11,
            _ => 0,
        };
    });
    held
}

pub fn current(cpu: usize) -> Option<TypedHandle<ProcessObject>> {
    let raw = CURRENT_PROCESS.get(cpu)?.load(Ordering::Acquire);
    (raw != NO_PROCESS).then(|| TypedHandle::from_u64(raw))
}

pub fn current_handle() -> Option<TypedHandle<ProcessObject>> {
    current(crate::scheduler::percpu::cpu_id())
}

/// Where the current process's objects live, per CPU. Written and read only by
/// its own CPU with interrupts masked.
#[repr(align(64))]
struct PinCache {
    key: AtomicU64,
    process: AtomicPtr<ProcessObject>,
    space: AtomicPtr<AddressSpaceObject>,
}
static PIN_CACHE: [PinCache; crate::scheduler::percpu::MAX_CPUS] = [const {
    PinCache {
        key: AtomicU64::new(0),
        process: AtomicPtr::new(core::ptr::null_mut()),
        space: AtomicPtr::new(core::ptr::null_mut()),
    }
};
    crate::scheduler::percpu::MAX_CPUS];

/// The agent the current process acts as; `None` for everybody else.
#[inline]
pub fn current_agent() -> Option<&'static crate::agent::Agent> {
    with_current_access(|process, _| unsafe { process.agent.load(Ordering::Acquire).as_ref() })
        .flatten()
}

pub fn current_pid() -> u64 {
    with_current_access(|process, _| process.pid).unwrap_or(0)
}

/// Whether the current process was given the GPU.
#[inline]
pub fn current_has_graphics() -> bool {
    with_current_access(|process, _| process.graphics.load(Ordering::Acquire)).unwrap_or(false)
}

/// Stable references acquired under the lifecycle locks and then used without
/// holding either global arena. Chunked arenas never move active slots; pin
/// counts prevent a future reaper from reclaiming either object mid-syscall.
pub struct CurrentProcessPin {
    process: *const ProcessObject,
    address_space: *const AddressSpaceObject,
}

unsafe impl Send for CurrentProcessPin {}

impl CurrentProcessPin {
    pub fn process(&self) -> &ProcessObject {
        unsafe { &*self.process }
    }

    pub fn address_space(&self) -> &AddressSpaceObject {
        unsafe { &*self.address_space }
    }
}

impl Drop for CurrentProcessPin {
    fn drop(&mut self) {
        unsafe {
            (*self.address_space).unpin();
            (*self.process).unpin();
        }
    }
}

pub fn pin_current() -> Option<CurrentProcessPin> {
    let cpu = crate::scheduler::percpu::cpu_id();
    let handle = current(cpu)?;
    // Same process as last time on this CPU: its objects are where they were.
    // The handle carries a generation, so a match means the same process, and
    // a process that is current cannot be reaped (`is_departing`).
    let cache = &PIN_CACHE[cpu];
    if cache.key.load(Ordering::Acquire) == handle.as_u64() {
        let process = cache.process.load(Ordering::Relaxed);
        let address_space = cache.space.load(Ordering::Relaxed);
        unsafe {
            if (*process).pin_locked() {
                if (*address_space).pin_locked() {
                    return Some(CurrentProcessPin {
                        process,
                        address_space,
                    });
                }
                (*process).unpin();
            }
        }
        return None;
    }
    let (process_pointer, address_handle) = {
        let processes = PROCESSES.lock();
        let process = processes.as_ref()?.get(handle)?;
        if !process.pin_locked() {
            return None;
        }
        (
            process as *const ProcessObject,
            TypedHandle::<AddressSpaceObject>::from_raw_handle(process.address_space),
        )
    };
    let address_pointer = {
        let addresses = ADDRESS_SPACES.lock();
        let Some(space) = addresses
            .as_ref()
            .and_then(|arena| arena.get(address_handle))
        else {
            unsafe { (*process_pointer).unpin() };
            return None;
        };
        if !space.pin_locked() {
            unsafe { (*process_pointer).unpin() };
            return None;
        }
        space as *const AddressSpaceObject
    };
    cache.key.store(0, Ordering::Release);
    cache
        .process
        .store(process_pointer as *mut _, Ordering::Relaxed);
    cache
        .space
        .store(address_pointer as *mut _, Ordering::Relaxed);
    cache.key.store(handle.as_u64(), Ordering::Release);
    Some(CurrentProcessPin {
        process: process_pointer,
        address_space: address_pointer,
    })
}

/// Lock-free-at-use syscall accessor. Only short generation validation and pin
/// increments happen beneath the lifecycle locks.
pub fn with_current_access<R>(
    f: impl FnOnce(&ProcessObject, &AddressSpaceObject) -> R,
) -> Option<R> {
    let pin = pin_current()?;
    Some(f(pin.process(), pin.address_space()))
}

fn with_current_control<R>(f: impl FnOnce(&mut ProcessObject) -> R) -> Option<R> {
    let handle = current(crate::scheduler::percpu::cpu_id())?;
    let mut processes = PROCESSES.lock();
    Some(f(processes.as_mut()?.get_mut(handle)?))
}

pub fn with_address_space_mut<R>(
    handle: TypedHandle<AddressSpaceObject>,
    f: impl FnOnce(&mut AddressSpaceObject) -> R,
) -> Option<R> {
    let mut addresses = ADDRESS_SPACES.lock();
    let space = addresses.as_mut()?.get_mut(handle)?;
    let tagged_root = space.cr3();
    let before = crate::scheduler::pcid::mapping_generation(tagged_root);
    let result = f(space);
    let after = crate::scheduler::pcid::mapping_generation(tagged_root);
    drop(addresses);
    if after != before {
        unsafe { crate::scheduler::pcid::synchronize(tagged_root, after) };
    }
    Some(result)
}

pub fn address_space_root(handle: TypedHandle<AddressSpaceObject>) -> Option<u64> {
    ADDRESS_SPACES
        .lock()
        .as_ref()?
        .get(handle)
        .map(AddressSpaceObject::cr3)
}

pub fn allocate_thread_id(process_handle: TypedHandle<ProcessObject>) -> Result<u64, &'static str> {
    let processes = PROCESSES.lock();
    let process = processes
        .as_ref()
        .and_then(|arena| arena.get(process_handle))
        .ok_or("process: invalid process handle")?;
    Ok(process.allocate_tid())
}

pub fn bind_main_thread(
    process_handle: TypedHandle<ProcessObject>,
    thread: EmuruHandle,
) -> Result<(), &'static str> {
    let mut processes = PROCESSES.lock();
    let process = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(process_handle))
        .ok_or("process: invalid process handle")?;
    if process.main_thread.is_some() {
        return Err("process: main thread already bound");
    }
    process.main_thread = Some(thread);
    Ok(())
}

pub fn set_parent(
    child: TypedHandle<ProcessObject>,
    parent: TypedHandle<ProcessObject>,
) -> Result<(), &'static str> {
    let mut processes = PROCESSES.lock();
    let child_object = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(child))
        .ok_or("process: invalid child")?;
    if child_object.parent.is_some() || child.as_u64() == parent.as_u64() {
        return Err("process: invalid parent relationship");
    }
    child_object.parent = Some(parent.as_raw());
    Ok(())
}

pub unsafe fn issue_object_capability(
    process_handle: TypedHandle<ProcessObject>,
    rights: Rights,
    authority: &'static AuthorityRecord,
) -> Result<CapabilityToken, &'static str> {
    let mut processes = PROCESSES.lock();
    let process = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(process_handle))
        .ok_or("process: invalid capability recipient")?;
    if authority.object().type_id() == crate::objects::TYPE_ID_GPU_ADAPTER {
        process.graphics.store(true, Ordering::Release);
    }
    process
        .capabilities
        .issue_bootstrap(process.principal, rights, process.pid, authority)
        .map_err(|_| "process: recipient capability space full")
}

/// Validates a process-local token for an explicitly named right and object
/// type. This is used by control-plane services when transferring an existing
/// object into another fixed-capacity capability space.
pub fn authorize_owned_capability(
    process_handle: TypedHandle<ProcessObject>,
    token: CapabilityToken,
    required_rights: Rights,
    expected_object_type: u16,
) -> Result<AuthorityGrant, &'static str> {
    let processes = PROCESSES.lock();
    let process = processes
        .as_ref()
        .and_then(|arena| arena.get(process_handle))
        .ok_or("process: invalid capability owner")?;
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject: process.principal,
            required_rights,
            expected_object_type,
            context: process.pid,
        })
        .map_err(|_| "process: capability transfer denied")
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WaitRegistration {
    Complete(u64),
    Registered,
}

pub fn register_waiter(
    caller: TypedHandle<ProcessObject>,
    child_pid: u64,
    task: EmuruHandle,
) -> Result<WaitRegistration, &'static str> {
    let child_handle = PROCESS_INDEX
        .lock()
        .as_ref()
        .and_then(|index| index.get(&child_pid).copied())
        .ok_or("process: unknown pid")?;
    let mut processes = PROCESSES.lock();
    let child = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(child_handle))
        .ok_or("process: stale pid")?;
    if child.parent != Some(caller.as_raw()) {
        return Err("process: wait denied for non-child");
    }
    match child.state {
        ProcessState::Exited(code) => Ok(WaitRegistration::Complete(code)),
        ProcessState::Faulted { vector, code } => Ok(WaitRegistration::Complete(
            0x8000_0000_0000_0000 | ((vector as u64) << 48) | (code & 0x0000_ffff_ffff_ffff),
        )),
        _ => {
            child.add_waiter(task)?;
            Ok(WaitRegistration::Registered)
        }
    }
}

fn finish_current(state: ProcessState, result: u64) {
    let Some(handle) = current_handle() else {
        return;
    };
    // Mark this CPU as still running on the dying thread *before* the state
    // change makes the process reapable: a parent on another CPU may wait and
    // reap within microseconds, while this CPU still has to return through the
    // thread's kernel stack and page tables.
    let cpu = crate::scheduler::percpu::cpu_id();
    if let Some(task) = crate::scheduler::percpu::current_task(cpu) {
        crate::scheduler::percpu::set_departing(cpu, task);
    }
    let used = cpu_time_of(handle);
    let (pid, waiters) = {
        let mut processes = PROCESSES.lock();
        let Some(process) = processes.as_mut().and_then(|arena| arena.get_mut(handle)) else {
            return;
        };
        process.state = state;
        if let Some(agent) = unsafe { process.agent.load(Ordering::Acquire).as_ref() } {
            agent.cpu_finished_us.fetch_add(used, Ordering::AcqRel);
        }
        (process.pid, process.take_waiters())
    };
    // Anything this process was moving stops now, not when it is collected.
    crate::topic::release_holder(pid);
    // Process death is an unconditional resource boundary.  In particular,
    // remove compositor layers before waking a waiter that may launch the next
    // foreground application.  This also contains surfaces left behind by a
    // userspace fault or a missed explicit capability close.
    crate::gpu::close_surfaces_for_pid(pid);
    // Windows, GPU objects and anonymous memory are released later, from an
    // ordinary syscall context: process death can occur inside a fault
    // handler where deep teardown work must not run.
    queue_teardown(pid);
    for waiter in waiters {
        unsafe { crate::scheduler::wake_task_with_result(waiter, result) };
    }
}

pub fn authorize_console(
    process: &ProcessObject,
    token: CapabilityToken,
    subject: PrincipalId,
    operation: u8,
    required_rights: Rights,
) -> Result<(), crate::objects::AccessDenial> {
    if operation != CONSOLE_WRITE_OPERATION {
        return Err(crate::objects::AccessDenial::WrongContext);
    }
    process
        .capabilities
        .authorize(AccessRequest {
            token,
            subject,
            required_rights,
            expected_object_type: TYPE_ID_CONSOLE,
            context: process.pid,
        })
        .map(|_| ())
}

pub fn mark_exited(code: u64) {
    finish_current(ProcessState::Exited(code), code);
}

pub fn mark_running() {
    let _ = with_current_control(|process| process.state = ProcessState::Running);
}

pub fn mark_faulted(vector: u8, code: u64) {
    let result = 0x8000_0000_0000_0000 | ((vector as u64) << 48) | (code & 0x0000_ffff_ffff_ffff);
    finish_current(ProcessState::Faulted { vector, code }, result);
}

pub fn state(handle: TypedHandle<ProcessObject>) -> Option<ProcessState> {
    PROCESSES
        .lock()
        .as_ref()?
        .get(handle)
        .map(|process| process.state)
}

pub fn close_capability(
    handle: TypedHandle<ProcessObject>,
    token: CapabilityToken,
) -> Result<(), &'static str> {
    let descriptor = {
        let processes = PROCESSES.lock();
        let process = processes
            .as_ref()
            .and_then(|arena| arena.get(handle))
            .ok_or("process: invalid process handle")?;
        let descriptor = process
            .capabilities
            .inspect(token)
            .map_err(|_| "process: stale capability")?;
        process
            .capabilities
            .close(token)
            .map_err(|_| "process: stale capability")?;
        if descriptor.object.type_id() == crate::objects::TYPE_ID_GPU_ADAPTER {
            process.graphics.store(false, Ordering::Release);
        }
        descriptor
    };
    release_descriptor(descriptor);
    Ok(())
}

fn release_descriptor(descriptor: crate::objects::CapabilityDescriptor) {
    match descriptor.object.type_id() {
        crate::objects::TYPE_ID_PIPE => {
            crate::ipc::release_capability(descriptor.object, descriptor.rights)
        }
        crate::objects::TYPE_ID_FILE_HANDLE => crate::fs_service::close(descriptor.object),
        crate::objects::TYPE_ID_DISPLAY_LEASE => crate::display::release_lease(descriptor.context),
        crate::objects::TYPE_ID_SURFACE => {
            crate::gpu::close_surface(descriptor.object, descriptor.context)
        }
        crate::objects::TYPE_ID_TCP_LISTENER => crate::net::tcp_unlisten(descriptor.object.index()),
        crate::objects::TYPE_ID_TCP_CONNECTION => crate::net::tcp_close(descriptor.object.index()),
        crate::objects::TYPE_ID_TOPIC => {
            crate::topic::close(descriptor.object, descriptor.context, descriptor.rights)
        }
        _ => {}
    }
}

/// Deterministically collects a terminal child after its parent has observed
/// the wait result. All fixed-capacity capabilities are torn down, owned pages
/// and the kernel stack are returned, and every stale object handle advances a
/// generation before the PID leaves the index.
pub unsafe fn reap_child(
    parent: TypedHandle<ProcessObject>,
    child_pid: u64,
) -> Result<(), &'static str> {
    let child_handle = PROCESS_INDEX
        .lock()
        .as_ref()
        .and_then(|index| index.get(&child_pid).copied())
        .ok_or("process: unknown child pid")?;
    let (address_space, main_thread, descriptors) = {
        let processes = PROCESSES.lock();
        let child = processes
            .as_ref()
            .and_then(|arena| arena.get(child_handle))
            .ok_or("process: stale child pid")?;
        if child.parent != Some(parent.as_raw())
            || !matches!(
                child.state,
                ProcessState::Exited(_) | ProcessState::Faulted { .. }
            )
            || child.pin_count() != 0
        {
            return Err("process: child is not reapable");
        }
        (
            TypedHandle::<AddressSpaceObject>::from_raw_handle(child.address_space),
            child
                .main_thread
                .ok_or("process: child has no main thread")?,
            child.capabilities.active_descriptors(),
        )
    };

    // The CPU that ran the child's exit may still be returning through the
    // child's kernel stack, or idling on its page tables. Freeing either under
    // it corrupts a live frame (observed: iretq into a zeroed context). That
    // CPU clears the mark at its next kernel entry, so this wait is bounded by
    // one timer tick; if it ever is not, keep the zombie instead of crashing.
    let root = ADDRESS_SPACES
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(address_space))
        .map(|space| space.root())
        .ok_or("process: stale address space")?;
    let deadline = crate::sleep::now_us().saturating_add(250_000);
    while crate::scheduler::percpu::is_departing(main_thread)
        || crate::scheduler::pcid::root_in_use(root)
    {
        if crate::sleep::now_us() > deadline {
            crate::serial_log!(
                "process: pid {} still leaving a CPU; reap deferred",
                child_pid
            );
            return Err("process: child still leaving a CPU");
        }
        core::hint::spin_loop();
    }
    crate::scheduler::reap_terminated_task(main_thread)?;
    {
        let mut spaces = ADDRESS_SPACES.lock();
        let arena = spaces
            .as_mut()
            .ok_or("process: address arena unavailable")?;
        let space = arena
            .get(address_space)
            .ok_or("process: stale address space")?;
        if space.pin_count() != 0 {
            return Err("process: address space is pinned");
        }
        arena.free(address_space)?;
    }
    {
        let mut processes = PROCESSES.lock();
        processes
            .as_mut()
            .ok_or("process: process arena unavailable")?
            .free(child_handle)?;
    }
    PROCESS_INDEX
        .lock()
        .as_mut()
        .ok_or("process: pid index unavailable")?
        .remove(&child_pid);
    retire_control_authority(child_handle);
    for descriptor in descriptors {
        release_descriptor(descriptor);
    }
    Ok(())
}

/// Installs a deliberately wrong-typed capability for the ring-3 hostile test.
/// It has the requested bit pattern but names a ProcessObject, proving that the
/// syscall checks object type rather than treating rights bits as sufficient.
pub unsafe fn issue_wrong_type_test_capability(
    created: CreatedProcess,
) -> Result<CapabilityToken, &'static str> {
    let policy = PolicyId::new(0x5752_4f4e_4754_5950).unwrap();
    let authority: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(created.process.as_raw(), policy, 1)
            .map_err(|_| "process: wrong-type authority creation failed")?,
    ));
    let mut processes = PROCESSES.lock();
    let process = processes
        .as_mut()
        .and_then(|arena| arena.get_mut(created.process))
        .ok_or("process: invalid process handle")?;
    process
        .capabilities
        .issue_bootstrap(
            created.principal,
            Rights::from_bits(CONSOLE_WRITE_RIGHT),
            created.pid,
            authority,
        )
        .map_err(|_| "process: wrong-type capability issuance failed")
}

/// Authority record for process-control capabilities naming `process`.
pub fn control_authority(
    process: TypedHandle<ProcessObject>,
) -> Result<&'static AuthorityRecord, &'static str> {
    let mut map = CONTROL_AUTHORITIES.lock();
    let map = map.get_or_insert_with(BTreeMap::new);
    if let Some(record) = map.get(&process.as_u64()) {
        return Ok(*record);
    }
    let policy = PolicyId::new(0x5052_4f43_4354_524c).unwrap();
    let record: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(process.as_raw(), policy, 1)
            .map_err(|_| "process: control authority creation failed")?,
    ));
    map.insert(process.as_u64(), record);
    Ok(record)
}

fn retire_control_authority(process: TypedHandle<ProcessObject>) {
    if let Some(record) = CONTROL_AUTHORITIES
        .lock()
        .as_mut()
        .and_then(|map| map.remove(&process.as_u64()))
    {
        record.retire();
    }
}

/// Resolves a process-control capability held by `holder` to the pid it names.
pub fn authorize_control(
    holder: TypedHandle<ProcessObject>,
    token: CapabilityToken,
    required: u64,
) -> Result<u64, &'static str> {
    let grant = authorize_owned_capability(
        holder,
        token,
        Rights::from_bits(required),
        crate::objects::TYPE_ID_PROCESS,
    )?;
    pid_of(TypedHandle::from_raw_handle(grant.object)).ok_or("process: target has been reaped")
}

/// Ark identity of a process: (pid, session, session origin, lease expiry).
#[derive(Debug, Clone, Copy)]
pub struct Identity {
    pub pid: u64,
    pub session: u64,
    pub origin: u64,
    pub lease_until: u64,
    pub spawn_session: u64,
}

impl Identity {
    pub fn elevated(&self) -> bool {
        self.lease_until > crate::sleep::now_us()
    }
    /// Principals this process can present to a policy: its session, plus
    /// the session's authenticated form while an elevation lease is live.
    pub fn approvals(&self) -> alloc::vec::Vec<u64> {
        let mut out = alloc::vec![self.session];
        // An agent reaches what its sponsor reaches, never what the sponsor
        // could reach by typing a password.
        if let Some(agent) = crate::agent::get(self.session) {
            out.push(agent.sponsor);
            return out;
        }
        if self.elevated() {
            out.push(self.session | crate::ark::identity::AUTH_BIT);
        }
        out
    }
}

fn identity_of_object(process: &ProcessObject) -> Identity {
    Identity {
        pid: process.pid,
        session: process.session.load(Ordering::Acquire),
        origin: process.session_origin.load(Ordering::Acquire),
        lease_until: process.lease_until.load(Ordering::Acquire),
        spawn_session: process.spawn_session.load(Ordering::Acquire),
    }
}

pub fn identity(handle: TypedHandle<ProcessObject>) -> Option<Identity> {
    PROCESSES
        .lock()
        .as_ref()?
        .get(handle)
        .map(identity_of_object)
}

pub fn current_identity() -> Option<Identity> {
    identity(current_handle()?)
}

pub fn handle_of_pid(pid: u64) -> Option<TypedHandle<ProcessObject>> {
    PROCESS_INDEX.lock().as_ref()?.get(&pid).copied()
}

pub fn identity_of_pid(pid: u64) -> Option<Identity> {
    identity(handle_of_pid(pid)?)
}

/// Changes the ark session of a process. Only the broker calls this, after
/// authenticating the principal (login) or for a freshly created child.
pub fn set_session(handle: TypedHandle<ProcessObject>, session: u64, origin: u64) {
    if let Some(process) = PROCESSES
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(handle))
    {
        process.session.store(session, Ordering::Release);
        process.session_origin.store(origin, Ordering::Release);
        process.lease_until.store(0, Ordering::Release);
        process
            .agent
            .store(agent_pointer(session), Ordering::Release);
    }
}

fn agent_pointer(session: u64) -> *mut crate::agent::Agent {
    crate::agent::get(session).map_or(core::ptr::null_mut(), |agent| agent as *const _ as *mut _)
}

pub fn set_lease(handle: TypedHandle<ProcessObject>, until: u64) {
    if let Some(process) = PROCESSES
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(handle))
    {
        process.lease_until.store(until, Ordering::Release);
    }
}

pub fn set_spawn_session(handle: TypedHandle<ProcessObject>, session: u64) {
    if let Some(process) = PROCESSES
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(handle))
    {
        process.spawn_session.store(session, Ordering::Release);
    }
}

/// Spawn-time inheritance: the child acts for the parent's session (or the
/// session the parent was explicitly told to start), and receives the
/// parent's elevation lease only when the spawn asks for it.
pub fn inherit_identity(
    parent: TypedHandle<ProcessObject>,
    child: TypedHandle<ProcessObject>,
    pass_lease: bool,
) {
    let Some(p) = identity(parent) else { return };
    let (session, origin) = if p.spawn_session != 0 {
        (p.spawn_session, p.session)
    } else {
        (p.session, p.origin)
    };
    if let Some(process) = PROCESSES.lock().as_ref().and_then(|arena| arena.get(child)) {
        process.session.store(session, Ordering::Release);
        process.session_origin.store(origin, Ordering::Release);
        process
            .agent
            .store(agent_pointer(session), Ordering::Release);
        let lease = if pass_lease && p.spawn_session == 0 && p.elevated() {
            p.lease_until
        } else {
            0
        };
        process.lease_until.store(lease, Ordering::Release);
    }
}

/// Live processes as (pid, identity), for ark listings.
pub fn identities() -> alloc::vec::Vec<Identity> {
    let handles: alloc::vec::Vec<TypedHandle<ProcessObject>> = PROCESS_INDEX
        .lock()
        .as_ref()
        .map(|index| index.values().copied().collect())
        .unwrap_or_default();
    let processes = PROCESSES.lock();
    let Some(arena) = processes.as_ref() else {
        return alloc::vec::Vec::new();
    };
    handles
        .into_iter()
        .filter_map(|h| arena.get(h))
        .map(identity_of_object)
        .collect()
}

/// Queues `pid` for termination. Running threads observe it at their next
/// syscall or user-mode timer interrupt; nothing is torn down from here.
pub fn request_termination(pid: u64) -> Result<(), &'static str> {
    if pid == 0 {
        return Err("process: invalid pid");
    }
    if KILL_PENDING
        .iter()
        .any(|slot| slot.load(Ordering::Acquire) == pid)
    {
        return Ok(());
    }
    for slot in KILL_PENDING.iter() {
        if slot
            .compare_exchange(0, pid, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            KILL_COUNT.fetch_add(1, Ordering::AcqRel);
            return Ok(());
        }
    }
    Err("process: termination queue full")
}

/// Called on syscall entry and user-mode timer ticks. Returns true when the
/// current process has a pending termination (the slot is consumed).
#[inline]
pub fn take_current_termination() -> bool {
    if KILL_COUNT.load(Ordering::Acquire) == 0 {
        return false;
    }
    let Some(handle) = current_handle() else {
        return false;
    };
    let Some(pid) = pid_of(handle) else {
        return false;
    };
    for slot in KILL_PENDING.iter() {
        if slot
            .compare_exchange(pid, 0, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            KILL_COUNT.fetch_sub(1, Ordering::AcqRel);
            return true;
        }
    }
    false
}

pub fn mark_killed() {
    finish_current(ProcessState::Exited(KILLED_STATUS), KILLED_STATUS);
}

pub fn set_adopter(handle: TypedHandle<ProcessObject>) {
    ADOPTER.store(handle.as_u64(), Ordering::Release);
}

/// At death: hand children to the adopter (so they are always reapable) and
/// close pipe endpoints, so readers see end-of-stream without waiting for the
/// dead process to be reaped.
fn release_at_death(pid: u64) {
    let adopter = ADOPTER.load(Ordering::Acquire);
    let handle = PROCESS_INDEX
        .lock()
        .as_ref()
        .and_then(|index| index.get(&pid).copied());
    let Some(handle) = handle else { return };
    if adopter != 0 && adopter != handle.as_u64() {
        let handles: alloc::vec::Vec<TypedHandle<ProcessObject>> = PROCESS_INDEX
            .lock()
            .as_ref()
            .map(|index| index.values().copied().collect())
            .unwrap_or_default();
        let adopter_raw = EmuruHandle::from_raw(adopter);
        let mut processes = PROCESSES.lock();
        if let Some(arena) = processes.as_mut() {
            for child in handles {
                if let Some(object) = arena.get_mut(child) {
                    if object.parent == Some(handle.as_raw()) {
                        object.parent = Some(adopter_raw);
                    }
                }
            }
        }
    }
    let pipes: alloc::vec::Vec<CapabilityToken> = {
        let processes = PROCESSES.lock();
        let Some(process) = processes.as_ref().and_then(|arena| arena.get(handle)) else {
            return;
        };
        // Teardown is deferred; act only on a process that is still dead
        // (the in-kernel test harness re-runs programs in one process).
        if !matches!(
            process.state,
            ProcessState::Exited(_) | ProcessState::Faulted { .. }
        ) {
            return;
        }
        process
            .capabilities
            .active_tokens()
            .into_iter()
            .filter(|(_, descriptor)| descriptor.object.type_id() == crate::objects::TYPE_ID_PIPE)
            .map(|(token, _)| token)
            .collect()
    };
    for token in pipes {
        let _ = close_capability(handle, token);
    }
}

pub fn pid_of(handle: TypedHandle<ProcessObject>) -> Option<u64> {
    PROCESSES
        .lock()
        .as_ref()?
        .get(handle)
        .map(|process| process.pid)
}

const TEARDOWN_SLOTS: usize = 64;
static TEARDOWN_QUEUE: [core::sync::atomic::AtomicU64; TEARDOWN_SLOTS] =
    [const { core::sync::atomic::AtomicU64::new(0) }; TEARDOWN_SLOTS];
static TEARDOWN_PENDING: core::sync::atomic::AtomicBool =
    core::sync::atomic::AtomicBool::new(false);

fn queue_teardown(pid: u64) {
    for slot in TEARDOWN_QUEUE.iter() {
        if slot
            .compare_exchange(0, pid, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            TEARDOWN_PENDING.store(true, Ordering::Release);
            return;
        }
    }
    // Queue full (64 simultaneous deaths): tear down inline as a fallback.
    teardown_resources(pid);
}

fn teardown_resources(pid: u64) {
    release_at_death(pid);
    crate::wm::release_pid(pid);
    crate::rayleigh::release_pid(pid);
    crate::topic::release_pid(pid);
    crate::usr::release_pid(pid);
    crate::sysinfo::note_exit(pid);
}

/// Cheap check used on every syscall entry.
#[inline]
pub fn teardown_pending() -> bool {
    TEARDOWN_PENDING.load(Ordering::Acquire)
}

pub fn run_deferred_teardown() {
    if !TEARDOWN_PENDING.swap(false, Ordering::AcqRel) {
        return;
    }
    for slot in TEARDOWN_QUEUE.iter() {
        let pid = slot.swap(0, Ordering::AcqRel);
        if pid != 0 {
            teardown_resources(pid);
        }
    }
}

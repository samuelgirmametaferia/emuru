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
        slot.store(
            process.map_or(NO_PROCESS, TypedHandle::as_u64),
            Ordering::Release,
        );
    }
}

pub fn current(cpu: usize) -> Option<TypedHandle<ProcessObject>> {
    let raw = CURRENT_PROCESS.get(cpu)?.load(Ordering::Acquire);
    (raw != NO_PROCESS).then(|| TypedHandle::from_u64(raw))
}

pub fn current_handle() -> Option<TypedHandle<ProcessObject>> {
    current(crate::scheduler::percpu::cpu_id())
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
    let handle = current(crate::scheduler::percpu::cpu_id())?;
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
    let (pid, waiters) = {
        let mut processes = PROCESSES.lock();
        let Some(process) = processes.as_mut().and_then(|arena| arena.get_mut(handle)) else {
            return;
        };
        process.state = state;
        (process.pid, process.take_waiters())
    };
    // Process death is an unconditional resource boundary.  In particular,
    // remove compositor layers before waking a waiter that may launch the next
    // foreground application.  This also contains surfaces left behind by a
    // userspace fault or a missed explicit capability close.
    crate::gpu::close_surfaces_for_pid(pid);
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

use super::DriverError;
use crate::objects::{
    AuthorityRecord, CapabilitySpace, CapabilityToken, ChunkedObjectArena, EmuruHandle,
    InterruptObject, PolicyId, PrincipalId, Rights, TypedHandle,
};
use crate::sync::Spinlock;
use core::sync::atomic::{AtomicPtr, AtomicUsize, Ordering};

const INTERRUPT_POLICY: u64 = 0x4452_5649_5251_0001;
static INTERRUPTS: Spinlock<Option<ChunkedObjectArena<InterruptObject>>> = Spinlock::new(None);
static ROUTES: [AtomicPtr<InterruptObject>; 256] =
    [const { AtomicPtr::new(core::ptr::null_mut()) }; 256];
static NATIVE_HANDLERS: [AtomicUsize; 256] = [const { AtomicUsize::new(0) }; 256];

pub type NativeInterruptHandler = fn(u8);

#[derive(Debug, Clone, Copy)]
pub struct InterruptGrant {
    pub handle: TypedHandle<InterruptObject>,
    pub capability: CapabilityToken,
    pub vector: u8,
}

pub fn init() {
    let mut interrupts = INTERRUPTS.lock();
    if interrupts.is_none() {
        *interrupts = Some(ChunkedObjectArena::new(16));
    }
}

pub(crate) unsafe fn register(
    capabilities: &CapabilitySpace<'static>,
    principal: PrincipalId,
    driver_id: u64,
    vector: u8,
    rights: Rights,
) -> Result<InterruptGrant, DriverError> {
    init();
    if !(48..128).contains(&vector)
        || !ROUTES[vector as usize].load(Ordering::Acquire).is_null()
        || NATIVE_HANDLERS[vector as usize].load(Ordering::Acquire) != 0
    {
        return Err(DriverError::InvalidConfiguration);
    }
    let object =
        InterruptObject::new(driver_id, vector).ok_or(DriverError::InvalidConfiguration)?;
    let handle = INTERRUPTS
        .lock()
        .as_mut()
        .unwrap()
        .allocate(object)
        .ok_or(DriverError::ArenaExhausted)?;
    let (object_ptr, authority_ptr) = {
        let mut interrupts = INTERRUPTS.lock();
        let interrupt = interrupts.as_mut().unwrap().get_mut(handle).unwrap();
        let object_ptr = interrupt as *mut InterruptObject;
        let policy = PolicyId::new(INTERRUPT_POLICY).unwrap();
        let authority = interrupt
            .install_authority(AuthorityRecord::new(handle.as_raw(), policy, 1).unwrap())
            .unwrap() as *const AuthorityRecord;
        (object_ptr, authority)
    };
    if ROUTES[vector as usize]
        .compare_exchange(
            core::ptr::null_mut(),
            object_ptr,
            Ordering::AcqRel,
            Ordering::Acquire,
        )
        .is_err()
    {
        INTERRUPTS.lock().as_mut().unwrap().free(handle).ok();
        return Err(DriverError::InvalidConfiguration);
    }
    let authority: &'static AuthorityRecord = &*authority_ptr;
    let capability = match capabilities.issue_bootstrap(principal, rights, driver_id, authority) {
        Ok(token) => token,
        Err(_) => {
            ROUTES[vector as usize].store(core::ptr::null_mut(), Ordering::Release);
            INTERRUPTS.lock().as_mut().unwrap().free(handle).ok();
            return Err(DriverError::CapabilityFailure);
        }
    };
    Ok(InterruptGrant {
        handle,
        capability,
        vector,
    })
}

/// Hardware interrupt fast path. The object is never freed while routed.
#[inline(always)]
pub fn signal(vector: u8) {
    let native = NATIVE_HANDLERS[vector as usize].load(Ordering::Acquire);
    if native != 0 {
        let handler: NativeInterruptHandler = unsafe { core::mem::transmute(native) };
        handler(vector);
    }
    let pointer = ROUTES[vector as usize].load(Ordering::Acquire);
    if !pointer.is_null() {
        unsafe {
            (&*pointer).signal();
        }
    }
}

/// Reserves a device vector for a native bootstrap transport. The callback is
/// invoked directly from the interrupt fast path and therefore must remain
/// lock-free, allocation-free, and bounded.
pub fn register_native(vector: u8, handler: NativeInterruptHandler) -> Result<(), DriverError> {
    if !(48..128).contains(&vector)
        || !ROUTES[vector as usize].load(Ordering::Acquire).is_null()
        || NATIVE_HANDLERS[vector as usize]
            .compare_exchange(0, handler as usize, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
    {
        return Err(DriverError::InvalidConfiguration);
    }
    Ok(())
}

pub fn unregister_native(vector: u8, handler: NativeInterruptHandler) -> bool {
    (48..128).contains(&vector)
        && NATIVE_HANDLERS[vector as usize]
            .compare_exchange(handler as usize, 0, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
}

pub(crate) fn pending_for_vector(vector: u8) -> u32 {
    let pointer = ROUTES[vector as usize].load(Ordering::Acquire);
    if pointer.is_null() {
        0
    } else {
        unsafe { (&*pointer).pending_count() }
    }
}

pub(crate) fn poll(object: EmuruHandle) -> Option<(u32, u64)> {
    INTERRUPTS
        .lock()
        .as_ref()?
        .get(TypedHandle::from_raw_handle(object))
        .map(InterruptObject::poll)
}

pub(crate) fn mask(object: EmuruHandle) -> bool {
    INTERRUPTS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(|interrupt| {
            interrupt.mask();
            true
        })
}

pub(crate) fn unmask(object: EmuruHandle) -> bool {
    INTERRUPTS
        .lock()
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(object)))
        .is_some_and(InterruptObject::unmask)
}

pub(crate) fn remove(
    object: EmuruHandle,
    token: CapabilityToken,
    capabilities: &CapabilitySpace<'static>,
) -> Result<(), DriverError> {
    let handle = TypedHandle::<InterruptObject>::from_raw_handle(object);
    let vector = {
        let interrupts = INTERRUPTS.lock();
        let interrupt = interrupts
            .as_ref()
            .and_then(|arena| arena.get(handle))
            .ok_or(DriverError::InvalidDevice)?;
        interrupt.mask();
        interrupt.retire();
        interrupt.vector()
    };
    let pointer = ROUTES[vector as usize].swap(core::ptr::null_mut(), Ordering::AcqRel);
    if pointer.is_null() {
        return Err(DriverError::InvalidDevice);
    }
    capabilities
        .close(token)
        .map_err(|_| DriverError::CapabilityFailure)?;
    // Keep the bounded object resident: an IRQ already in flight may have loaded
    // its pointer before route removal. With at most 80 device vectors this is a
    // simple, deterministic grace-period strategy without interrupt-side locks.
    Ok(())
}

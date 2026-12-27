//! Small helpers shared by the desktop-era syscalls (Rayleigh, windows,
//! anonymous memory, time): caller identity, checked user copies, and a
//! per-process virtual-address allocator for shared mappings.

use crate::objects::{
    AddressSpaceObject, MemoryFlags, MemoryResidency, SharedMemoryObject, TypedHandle, UserAccess,
    USER_ADDRESS_BASE,
};
use crate::sync::Spinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;
use alloc::vec::Vec;

pub const ERR_INVALID: u64 = (-22i64) as u64;
pub const ERR_FAULT: u64 = (-14i64) as u64;
pub const ERR_PERM: u64 = (-13i64) as u64;
pub const ERR_NOMEM: u64 = (-12i64) as u64;
pub const ERR_NOSYS: u64 = (-38i64) as u64;
pub const ERR_AGAIN: u64 = (-11i64) as u64;
pub const ERR_NOENT: u64 = (-2i64) as u64;

/// Dynamic mappings live in [base + 16 GiB, base + 400 GiB). Surfaces use the
/// top of the 512 GiB window and ELF images the bottom 64 MiB.
const DYNAMIC_START: u64 = USER_ADDRESS_BASE + (16u64 << 30);
const DYNAMIC_END: u64 = USER_ADDRESS_BASE + (400u64 << 30);

#[derive(Clone, Copy)]
pub struct Caller {
    pub pid: u64,
    pub address_space: TypedHandle<AddressSpaceObject>,
}

pub fn caller() -> Option<Caller> {
    crate::process::with_current_access(|process, _| Caller {
        pid: process.pid,
        address_space: TypedHandle::from_raw_handle(process.address_space),
    })
}

/// Copies `length` bytes from user memory into a fresh kernel buffer.
pub fn copy_in(address: u64, length: usize) -> Result<Vec<u8>, u64> {
    if length == 0 {
        return Ok(Vec::new());
    }
    let mut buffer = Vec::new();
    buffer.try_reserve_exact(length).map_err(|_| ERR_NOMEM)?;
    buffer.resize(length, 0);
    crate::process::with_current_access(|_, space| {
        crate::memory::validate_user_range(space, address, length, UserAccess::Read)
            .map_err(|_| ERR_FAULT)?;
        crate::memory::copy_from_user(space, &mut buffer, address).map_err(|_| ERR_FAULT)
    })
    .ok_or(ERR_PERM)??;
    Ok(buffer)
}

/// Reads one plain-old-data request structure from user memory.
pub fn read_struct<T: Copy>(address: u64, length: u64) -> Result<T, u64> {
    if length as usize != core::mem::size_of::<T>() {
        return Err(ERR_INVALID);
    }
    let bytes = copy_in(address, core::mem::size_of::<T>())?;
    Ok(unsafe { core::ptr::read_unaligned(bytes.as_ptr() as *const T) })
}

pub fn copy_out(address: u64, bytes: &[u8]) -> Result<(), u64> {
    if bytes.is_empty() {
        return Ok(());
    }
    crate::process::with_current_access(|_, space| {
        crate::memory::validate_user_range(space, address, bytes.len(), UserAccess::Write)
            .map_err(|_| ERR_FAULT)?;
        crate::memory::copy_to_user(space, address, bytes).map_err(|_| ERR_FAULT)
    })
    .ok_or(ERR_PERM)?
}

pub fn write_struct<T: Copy>(address: u64, value: &T) -> Result<(), u64> {
    let bytes = unsafe {
        core::slice::from_raw_parts(value as *const T as *const u8, core::mem::size_of::<T>())
    };
    copy_out(address, bytes)
}

struct VaState {
    next: u64,
}

static VA: Spinlock<BTreeMap<u64, VaState>> = Spinlock::new(BTreeMap::new());

fn allocate_va(pid: u64, bytes: u64) -> Option<u64> {
    let mut map = VA.lock();
    let state = map.entry(pid).or_insert(VaState {
        next: DYNAMIC_START,
    });
    // Leave one unmapped guard page between mappings.
    let address = state.next;
    let end = address.checked_add(bytes)?.checked_add(4096)?;
    if end > DYNAMIC_END {
        return None;
    }
    state.next = end;
    Some(address)
}

/// Memory that is shared between a process mapping, the kernel (via the HHDM)
/// and devices. Dropping it is deferred until no address space maps it.
pub struct SharedBuffer {
    pub object: Box<SharedMemoryObject>,
    pub user_address: u64,
    pub owner_space: Option<TypedHandle<AddressSpaceObject>>,
}

impl SharedBuffer {
    /// Allocates zeroed, pinned memory and (optionally) maps it into `caller`.
    pub fn allocate(caller: Option<Caller>, bytes: u64, writable: bool) -> Result<Self, u64> {
        let bytes = bytes.checked_add(4095).ok_or(ERR_NOMEM)? & !4095;
        if bytes == 0 || bytes > (512u64 << 20) {
            return Err(ERR_INVALID);
        }
        let owner = crate::objects::PrincipalId::new(0x5241_594c_0000_0001).unwrap();
        let object = unsafe {
            SharedMemoryObject::allocate(
                owner,
                bytes,
                MemoryFlags::READ | MemoryFlags::WRITE | MemoryFlags::SHARED,
                MemoryResidency::Pinned,
            )
        }
        .map_err(|_| ERR_NOMEM)?;
        let object = Box::new(object);
        let mut buffer = SharedBuffer {
            object,
            user_address: 0,
            owner_space: None,
        };
        if let Some(caller) = caller {
            let address = allocate_va(caller.pid, bytes).ok_or(ERR_NOMEM)?;
            let shared: &'static SharedMemoryObject =
                unsafe { &*(buffer.object.as_ref() as *const SharedMemoryObject) };
            let mapped =
                crate::process::with_address_space_mut(caller.address_space, |space| unsafe {
                    space.map_shared_memory(shared, address, writable)
                });
            if !matches!(mapped, Some(Ok(()))) {
                return Err(ERR_NOMEM);
            }
            buffer.user_address = address;
            buffer.owner_space = Some(caller.address_space);
        }
        Ok(buffer)
    }

    /// Maps this memory into another process as well. The kernel's own access
    /// is through the direct map and does not change.
    pub fn map_into(&self, caller: Caller, writable: bool) -> Result<u64, u64> {
        let address = allocate_va(caller.pid, self.size()).ok_or(ERR_NOMEM)?;
        let shared: &'static SharedMemoryObject =
            unsafe { &*(self.object.as_ref() as *const SharedMemoryObject) };
        match crate::process::with_address_space_mut(caller.address_space, |space| unsafe {
            space.map_shared_memory(shared, address, writable)
        }) {
            Some(Ok(())) => Ok(address),
            _ => Err(ERR_NOMEM),
        }
    }

    pub fn size(&self) -> u64 {
        self.object.size()
    }

    /// Physical extents for device scatter-gather.
    pub fn extents(&self) -> impl Iterator<Item = (u64, u64)> + '_ {
        self.object
            .extents()
            .iter()
            .map(|extent| (extent.physical, extent.bytes()))
    }

    /// Kernel pointer to the byte at `offset` and the contiguous run length.
    pub fn kernel_ptr(&self, offset: u64) -> Option<(*mut u8, u64)> {
        let mut base = 0u64;
        for extent in self.object.extents() {
            let bytes = extent.bytes();
            if offset < base + bytes {
                let within = offset - base;
                let pointer =
                    (crate::memory::vmm::get_hhdm_offset() + extent.physical + within) as *mut u8;
                return Some((pointer, bytes - within));
            }
            base += bytes;
        }
        None
    }

    /// Copies kernel bytes into the buffer at `offset`.
    pub fn write(&self, mut offset: u64, mut data: &[u8]) {
        while !data.is_empty() {
            let Some((pointer, run)) = self.kernel_ptr(offset) else {
                return;
            };
            let count = core::cmp::min(run as usize, data.len());
            unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), pointer, count) };
            data = &data[count..];
            offset += count as u64;
        }
    }

    pub fn read(&self, mut offset: u64, mut output: &mut [u8]) {
        while !output.is_empty() {
            let Some((pointer, run)) = self.kernel_ptr(offset) else {
                return;
            };
            let count = core::cmp::min(run as usize, output.len());
            unsafe { core::ptr::copy_nonoverlapping(pointer, output.as_mut_ptr(), count) };
            output = &mut output[count..];
            offset += count as u64;
        }
    }
}

pub fn unmap_from(space: TypedHandle<AddressSpaceObject>, address: u64) {
    let _ = crate::process::with_address_space_mut(space, |space| unsafe {
        space.unmap_shared_memory(address)
    });
}

impl Drop for SharedBuffer {
    fn drop(&mut self) {
        if let Some(space) = self.owner_space.take() {
            let address = self.user_address;
            let _ = crate::process::with_address_space_mut(space, |space| unsafe {
                space.unmap_shared_memory(address)
            });
        }
        // The boxed SharedMemoryObject frees its frames on drop, and leaks
        // them instead if any other address space still maps the object.
    }
}

// ---------------------------------------------------------------------------
// Anonymous memory (the libc heap's `mmap`).
// ---------------------------------------------------------------------------

static ANONYMOUS: Spinlock<BTreeMap<u64, Vec<SharedBuffer>>> = Spinlock::new(BTreeMap::new());
/// Which agent's memory budget each of those processes is charged to, so that
/// a process that exits gives its share back.
static CHARGED: Spinlock<BTreeMap<u64, &'static crate::agent::Agent>> =
    Spinlock::new(BTreeMap::new());

pub const MEMORY_MAP: u64 = 1;
pub const MEMORY_UNMAP: u64 = 2;

pub fn memory_syscall(operation: u64, argument: u64) -> u64 {
    let Some(caller) = caller() else {
        return ERR_PERM;
    };
    match operation {
        MEMORY_MAP => {
            let agent = crate::process::current_agent();
            let charged = argument.saturating_add(4095) & !4095;
            if agent.is_some_and(|a| !a.charge_memory(charged)) {
                return ERR_NOMEM;
            }
            let buffer = match SharedBuffer::allocate(Some(caller), argument, true) {
                Ok(buffer) => buffer,
                Err(error) => {
                    if let Some(agent) = agent {
                        agent.release_memory(charged);
                    }
                    return error;
                }
            };
            let address = buffer.user_address;
            if let Some(agent) = agent {
                CHARGED.lock().insert(caller.pid, agent);
            }
            ANONYMOUS.lock().entry(caller.pid).or_default().push(buffer);
            address
        }
        MEMORY_UNMAP => {
            let removed = {
                let mut map = ANONYMOUS.lock();
                let Some(list) = map.get_mut(&caller.pid) else {
                    return ERR_INVALID;
                };
                let Some(index) = list.iter().position(|b| b.user_address == argument) else {
                    return ERR_INVALID;
                };
                list.swap_remove(index)
            };
            if let Some(agent) = crate::process::current_agent() {
                agent.release_memory(removed.size());
            }
            drop(removed);
            0
        }
        _ => ERR_INVALID,
    }
}

/// Releases every anonymous mapping a dead process owned.
pub fn release_pid(pid: u64) {
    let removed = ANONYMOUS.lock().remove(&pid);
    if let Some(agent) = CHARGED.lock().remove(&pid) {
        agent.release_memory(removed.iter().flatten().map(|b| b.size()).sum());
    }
    drop(removed);
    VA.lock().remove(&pid);
}

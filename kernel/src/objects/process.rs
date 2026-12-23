use crate::memory::address::{PhysAddr, VirtAddr};
use crate::memory::{pmm, vmm};
use crate::objects::{CapabilitySpace, EmuruHandle, EmuruObject, PrincipalId, SharedMemoryObject};
use alloc::vec::Vec;
use core::fmt;
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};

pub const TYPE_ID_ADDRESS_SPACE: u16 = 0x0202;
pub const TYPE_ID_PROCESS: u16 = 0x0302;

pub const USER_ADDRESS_BASE: u64 = 0x0000_4000_0000_0000;
pub const USER_ADDRESS_SIZE: u64 = 1 << 39; // one private PML4 slot (512 GiB)
const USER_PML4_INDEX: usize = ((USER_ADDRESS_BASE >> 39) & 0x1ff) as usize;
const PTE_ADDR_MASK: u64 = 0x000f_ffff_ffff_f000;

#[repr(C, align(4096))]
struct RawPageTable {
    entries: [u64; 512],
}

struct SharedAddressMapping {
    object: *const SharedMemoryObject,
    base: u64,
    pages: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UserAccess {
    Read,
    Write,
    Execute,
}

/// A process address space with a private, explicitly bounded user PML4 slot.
/// Existing kernel mappings are shared by value at creation; all tables below
/// the user slot are owned and deterministically reclaimed by this object.
pub struct AddressSpaceObject {
    root: u64,
    pcid: u16,
    hhdm: u64,
    owned_tables: Vec<u64>,
    owned_frames: Vec<u64>,
    shared_mappings: Vec<SharedAddressMapping>,
    pins: AtomicU32,
    active: bool,
}

unsafe impl Send for AddressSpaceObject {}
unsafe impl Sync for AddressSpaceObject {}

impl fmt::Debug for AddressSpaceObject {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("AddressSpaceObject")
            .field("root", &format_args!("{:#x}", self.root))
            .field("pcid", &self.pcid)
            .field("owned_tables", &self.owned_tables.len())
            .field("owned_frames", &self.owned_frames.len())
            .field("shared_mappings", &self.shared_mappings.len())
            .field("active", &self.active)
            .finish()
    }
}

impl AddressSpaceObject {
    pub unsafe fn new() -> Result<Self, &'static str> {
        let hhdm = vmm::get_hhdm_offset();
        let mut current_root: u64;
        core::arch::asm!("mov {}, cr3", out(reg) current_root, options(nomem, nostack, preserves_flags));
        current_root &= PTE_ADDR_MASK;
        let root = pmm::allocate_frame(0).ok_or("address space: root allocation failed")?;
        let source = (hhdm + current_root) as *const RawPageTable;
        let target = (hhdm + root.as_u64()) as *mut RawPageTable;
        core::ptr::copy_nonoverlapping(source, target, 1);
        // The caller-selected user window is never inherited from the kernel.
        (*target).entries[USER_PML4_INDEX] = 0;
        Ok(Self {
            root: root.as_u64(),
            pcid: crate::scheduler::pcid::allocate(),
            hhdm,
            owned_tables: Vec::new(),
            owned_frames: Vec::new(),
            shared_mappings: Vec::new(),
            pins: AtomicU32::new(0),
            active: true,
        })
    }

    pub const fn root(&self) -> u64 {
        self.root
    }
    pub const fn cr3(&self) -> u64 {
        crate::scheduler::pcid::compose(self.root, self.pcid)
    }
    pub const fn user_start(&self) -> u64 {
        USER_ADDRESS_BASE
    }
    pub const fn user_end(&self) -> u64 {
        USER_ADDRESS_BASE + USER_ADDRESS_SIZE
    }

    /// Pins this stable chunked-arena object while a syscall uses its page
    /// tables without retaining the arena lock.
    pub(crate) fn pin_locked(&self) -> bool {
        if !self.active {
            return false;
        }
        self.pins.fetch_add(1, Ordering::AcqRel);
        true
    }

    pub(crate) fn unpin(&self) {
        let previous = self.pins.fetch_sub(1, Ordering::AcqRel);
        debug_assert!(previous != 0);
    }

    pub fn pin_count(&self) -> u32 {
        self.pins.load(Ordering::Acquire)
    }

    pub unsafe fn map_new_user_page(
        &mut self,
        address: u64,
        writable: bool,
        executable: bool,
    ) -> Result<u64, &'static str> {
        if !self.active || address & (vmm::PAGE_SIZE - 1) != 0 || !self.contains_range(address, 1) {
            return Err("address space: invalid user page address");
        }
        if self.translate_user(address, UserAccess::Read).is_some() {
            return Err("address space: user page already mapped");
        }
        let frame = pmm::allocate_frame(0).ok_or("address space: user frame allocation failed")?;
        core::ptr::write_bytes(
            (self.hhdm + frame.as_u64()) as *mut u8,
            0,
            vmm::PAGE_SIZE as usize,
        );
        if let Err(error) = self.map_user_page(address, frame.as_u64(), writable, executable) {
            pmm::free_frame(frame, 0);
            return Err(error);
        }
        self.owned_frames.push(frame.as_u64());
        Ok(frame.as_u64())
    }

    unsafe fn map_user_page(
        &mut self,
        address: u64,
        physical: u64,
        writable: bool,
        executable: bool,
    ) -> Result<(), &'static str> {
        let indices = vmm::PageIndices::from_addr(VirtAddr::new(address));
        if indices.pml4 != USER_PML4_INDEX {
            return Err("address space: mapping outside private PML4 slot");
        }
        let table_flags = vmm::flags::PRESENT | vmm::flags::WRITABLE | vmm::flags::USER_ACCESSIBLE;
        let root = &mut *((self.hhdm + self.root) as *mut RawPageTable);
        let pdpt_phys = self.ensure_child(&mut root.entries[indices.pml4], table_flags)?;
        let pdpt = &mut *((self.hhdm + pdpt_phys) as *mut RawPageTable);
        let pd_phys = self.ensure_child(&mut pdpt.entries[indices.pdpt], table_flags)?;
        let pd = &mut *((self.hhdm + pd_phys) as *mut RawPageTable);
        let pt_phys = self.ensure_child(&mut pd.entries[indices.pd], table_flags)?;
        let pt = &mut *((self.hhdm + pt_phys) as *mut RawPageTable);
        let mut leaf = physical | vmm::flags::PRESENT | vmm::flags::USER_ACCESSIBLE;
        if writable {
            leaf |= vmm::flags::WRITABLE;
        }
        if !executable {
            leaf |= vmm::flags::NO_EXECUTE;
        }
        pt.entries[indices.pt] = leaf;
        crate::scheduler::pcid::invalidate_local_if_active(self.cr3(), address);
        Ok(())
    }

    /// Maps an explicitly shared object without transferring ownership of its
    /// physical extents to this address space. The stable object reference is
    /// retained only to release the mapping count during address-space teardown.
    ///
    /// # Safety
    /// `shared` must reside in a stable object arena and must not be reclaimed
    /// until every address-space mapping has been released.
    pub unsafe fn map_shared_memory(
        &mut self,
        shared: &'static SharedMemoryObject,
        address: u64,
        writable: bool,
    ) -> Result<(), &'static str> {
        let size = shared.size();
        if !self.active
            || !shared.is_active()
            || address & (vmm::PAGE_SIZE - 1) != 0
            || size == 0
            || size & (vmm::PAGE_SIZE - 1) != 0
            || usize::try_from(size)
                .ok()
                .is_none_or(|length| !self.contains_range(address, length))
            || writable && !shared.flags().contains(crate::objects::MemoryFlags::WRITE)
        {
            return Err("address space: invalid shared mapping");
        }
        let pages = size / vmm::PAGE_SIZE;
        for page in 0..pages {
            let virtual_address = address + page * vmm::PAGE_SIZE;
            if self
                .translate_user(virtual_address, UserAccess::Read)
                .is_some()
            {
                return Err("address space: shared mapping collision");
            }
        }
        self.shared_mappings
            .try_reserve(1)
            .map_err(|_| "address space: shared mapping metadata allocation failed")?;
        if !shared.acquire_mapping() {
            return Err("address space: shared object inactive");
        }
        let mut mapped = 0u64;
        while mapped < pages {
            let virtual_address = address + mapped * vmm::PAGE_SIZE;
            let Some(physical) = shared.physical_page(mapped) else {
                for rollback in 0..mapped {
                    self.clear_user_page(address + rollback * vmm::PAGE_SIZE);
                }
                shared.release_mapping();
                return Err("address space: shared backing incomplete");
            };
            if let Err(error) = self.map_user_page(virtual_address, physical, writable, false) {
                for rollback in 0..mapped {
                    self.clear_user_page(address + rollback * vmm::PAGE_SIZE);
                }
                shared.release_mapping();
                return Err(error);
            }
            mapped += 1;
        }
        self.shared_mappings.push(SharedAddressMapping {
            object: shared as *const SharedMemoryObject,
            base: address,
            pages,
        });
        Ok(())
    }

    /// Removes one exact shared mapping. Partial unmaps are intentionally not
    /// supported: userspace must name the address returned by the object API.
    pub unsafe fn unmap_shared_memory(&mut self, address: u64) -> Result<(), &'static str> {
        let Some(index) = self
            .shared_mappings
            .iter()
            .position(|mapping| mapping.base == address)
        else {
            return Err("address space: shared mapping not found");
        };
        let mapping = self.shared_mappings.swap_remove(index);
        for page in 0..mapping.pages {
            self.clear_user_page(mapping.base + page * vmm::PAGE_SIZE);
        }
        (&*mapping.object).release_mapping();
        Ok(())
    }

    unsafe fn clear_user_page(&mut self, address: u64) {
        let indices = vmm::PageIndices::from_addr(VirtAddr::new(address));
        let root = &mut *((self.hhdm + self.root) as *mut RawPageTable);
        let pml4e = root.entries[indices.pml4];
        if pml4e & vmm::flags::PRESENT == 0 {
            return;
        }
        let pdpt = &mut *((self.hhdm + (pml4e & PTE_ADDR_MASK)) as *mut RawPageTable);
        let pdpte = pdpt.entries[indices.pdpt];
        if pdpte & vmm::flags::PRESENT == 0 || pdpte & vmm::flags::HUGE_PAGE != 0 {
            return;
        }
        let pd = &mut *((self.hhdm + (pdpte & PTE_ADDR_MASK)) as *mut RawPageTable);
        let pde = pd.entries[indices.pd];
        if pde & vmm::flags::PRESENT == 0 || pde & vmm::flags::HUGE_PAGE != 0 {
            return;
        }
        let pt = &mut *((self.hhdm + (pde & PTE_ADDR_MASK)) as *mut RawPageTable);
        pt.entries[indices.pt] = 0;
        crate::scheduler::pcid::invalidate_local_if_active(self.cr3(), address);
    }

    unsafe fn ensure_child(&mut self, entry: &mut u64, flags: u64) -> Result<u64, &'static str> {
        if *entry & vmm::flags::PRESENT != 0 {
            if *entry & vmm::flags::HUGE_PAGE != 0 {
                return Err("address space: huge-page collision");
            }
            return Ok(*entry & PTE_ADDR_MASK);
        }
        let frame = pmm::allocate_frame(0).ok_or("address space: page-table allocation failed")?;
        core::ptr::write_bytes(
            (self.hhdm + frame.as_u64()) as *mut u8,
            0,
            vmm::PAGE_SIZE as usize,
        );
        *entry = frame.as_u64() | flags;
        self.owned_tables.push(frame.as_u64());
        Ok(frame.as_u64())
    }

    pub fn contains_range(&self, address: u64, length: usize) -> bool {
        if length == 0 || !self.active || address < self.user_start() {
            return false;
        }
        address
            .checked_add(length as u64)
            .is_some_and(|end| end <= self.user_end() && end > address)
    }

    pub unsafe fn translate_user(&self, address: u64, access: UserAccess) -> Option<u64> {
        if !self.contains_range(address, 1) {
            return None;
        }
        let indices = vmm::PageIndices::from_addr(VirtAddr::new(address));
        let required = vmm::flags::PRESENT | vmm::flags::USER_ACCESSIBLE;
        let root = &*((self.hhdm + self.root) as *const RawPageTable);
        let pml4e = root.entries[indices.pml4];
        if pml4e & required != required {
            return None;
        }
        let pdpt = &*((self.hhdm + (pml4e & PTE_ADDR_MASK)) as *const RawPageTable);
        let pdpte = pdpt.entries[indices.pdpt];
        if pdpte & required != required || pdpte & vmm::flags::HUGE_PAGE != 0 {
            return None;
        }
        let pd = &*((self.hhdm + (pdpte & PTE_ADDR_MASK)) as *const RawPageTable);
        let pde = pd.entries[indices.pd];
        if pde & required != required || pde & vmm::flags::HUGE_PAGE != 0 {
            return None;
        }
        let pt = &*((self.hhdm + (pde & PTE_ADDR_MASK)) as *const RawPageTable);
        let pte = pt.entries[indices.pt];
        if pte & required != required {
            return None;
        }
        match access {
            UserAccess::Write if pte & vmm::flags::WRITABLE == 0 => return None,
            UserAccess::Execute if pte & vmm::flags::NO_EXECUTE != 0 => return None,
            _ => {}
        }
        Some((pte & PTE_ADDR_MASK) + indices.offset as u64)
    }

    pub unsafe fn switch_to(&self) {
        crate::scheduler::pcid::switch_to(self.cr3());
    }

    unsafe fn release(&mut self) {
        if !self.active {
            return;
        }
        while let Some(mapping) = self.shared_mappings.pop() {
            for page in 0..mapping.pages {
                self.clear_user_page(mapping.base + page * vmm::PAGE_SIZE);
            }
            (&*mapping.object).release_mapping();
        }
        for frame in self.owned_frames.drain(..) {
            pmm::free_frame(PhysAddr::new(frame), 0);
        }
        for table in self.owned_tables.drain(..).rev() {
            pmm::free_frame(PhysAddr::new(table), 0);
        }
        if self.root != 0 {
            pmm::free_frame(PhysAddr::new(self.root), 0);
            self.root = 0;
        }
        self.pcid = 0;
        self.active = false;
    }
}

impl EmuruObject for AddressSpaceObject {
    const TYPE_ID: u16 = TYPE_ID_ADDRESS_SPACE;
    fn destroy(&mut self) {
        unsafe {
            self.release();
        }
    }
}

impl Drop for AddressSpaceObject {
    fn drop(&mut self) {
        unsafe {
            self.release();
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProcessState {
    Created,
    Running,
    Exited(u64),
    Faulted { vector: u8, code: u64 },
}

pub struct ProcessObject {
    pub pid: u64,
    pub principal: PrincipalId,
    pub address_space: EmuruHandle,
    pub capabilities: CapabilitySpace<'static>,
    pub state: ProcessState,
    pub parent: Option<EmuruHandle>,
    pub main_thread: Option<EmuruHandle>,
    /// Ark session: the principal (human, agent or system) this process acts
    /// for. Inherited at spawn; changed only by the broker (login).
    pub session: AtomicU64,
    /// Principal that started the session (system for an auto-login desktop).
    pub session_origin: AtomicU64,
    /// Elevation lease expiry (µs since boot), 0 when not elevated. Handed to
    /// a child only when the spawn names SPAWN_FLAG_LEASE.
    pub lease_until: AtomicU64,
    /// Session that this process's next spawns run as (auto-login), 0 = own.
    pub spawn_session: AtomicU64,
    /// The agent this process acts as, or null. Follows `session`; kept as a
    /// pointer so the common case (not an agent) is one load.
    pub agent: core::sync::atomic::AtomicPtr<crate::agent::Agent>,
    /// Holds the GPU adapter capability: checked by the GPU and window calls.
    pub graphics: core::sync::atomic::AtomicBool,
    waiters: Vec<EmuruHandle>,
    next_tid: AtomicU64,
    pins: AtomicU32,
    active: bool,
}

unsafe impl Send for ProcessObject {}
unsafe impl Sync for ProcessObject {}

impl fmt::Debug for ProcessObject {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ProcessObject")
            .field("pid", &self.pid)
            .field("principal", &self.principal)
            .field("address_space", &self.address_space)
            .field("capability_capacity", &self.capabilities.capacity())
            .field("state", &self.state)
            .finish()
    }
}

impl ProcessObject {
    pub fn new(
        pid: u64,
        principal: PrincipalId,
        address_space: EmuruHandle,
        capability_capacity: u32,
    ) -> Result<Self, crate::objects::AuthorityError> {
        Ok(Self {
            pid,
            principal,
            address_space,
            capabilities: CapabilitySpace::new(capability_capacity)?,
            state: ProcessState::Created,
            parent: None,
            main_thread: None,
            // Kernel-created processes (pid 1, boot tests) act for the system
            // principal; spawned children inherit their parent's session.
            session: AtomicU64::new(crate::ark::identity::SYSTEM),
            session_origin: AtomicU64::new(crate::ark::identity::SYSTEM),
            lease_until: AtomicU64::new(0),
            spawn_session: AtomicU64::new(0),
            agent: core::sync::atomic::AtomicPtr::new(core::ptr::null_mut()),
            graphics: core::sync::atomic::AtomicBool::new(false),
            waiters: Vec::with_capacity(4),
            next_tid: AtomicU64::new(1),
            pins: AtomicU32::new(0),
            active: true,
        })
    }

    pub fn allocate_tid(&self) -> u64 {
        self.next_tid.fetch_add(1, Ordering::Relaxed)
    }

    pub(crate) fn pin_locked(&self) -> bool {
        if !self.active {
            return false;
        }
        self.pins.fetch_add(1, Ordering::AcqRel);
        true
    }

    pub(crate) fn unpin(&self) {
        let previous = self.pins.fetch_sub(1, Ordering::AcqRel);
        debug_assert!(previous != 0);
    }

    pub fn pin_count(&self) -> u32 {
        self.pins.load(Ordering::Acquire)
    }

    pub fn add_waiter(&mut self, task: EmuruHandle) -> Result<(), &'static str> {
        if self.waiters.len() >= 64 || self.waiters.contains(&task) {
            return Err("process: invalid or exhausted waiter set");
        }
        self.waiters.push(task);
        Ok(())
    }

    pub fn take_waiters(&mut self) -> Vec<EmuruHandle> {
        core::mem::take(&mut self.waiters)
    }
}

impl EmuruObject for ProcessObject {
    const TYPE_ID: u16 = TYPE_ID_PROCESS;
    fn destroy(&mut self) {
        self.active = false;
        if !matches!(
            self.state,
            ProcessState::Exited(_) | ProcessState::Faulted { .. }
        ) {
            self.state = ProcessState::Exited(u64::MAX);
        }
    }
}

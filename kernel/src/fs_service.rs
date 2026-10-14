//! Capability-facing ObjectFS file handles.

use crate::objects::{
    AuthorityRecord, CapabilityToken, ChunkedObjectArena, EmuruHandle, FileHandleObject, PolicyId,
    Rights, TypedHandle, TYPE_ID_ROOT_NAMESPACE,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use core::sync::atomic::{AtomicPtr, Ordering};

pub const FS_OPEN_OPERATION: u8 = 1;
pub const FS_READ_OPERATION: u8 = 2;
pub const FS_WRITE_OPERATION: u8 = 3;
pub const FS_LIST_OPERATION: u8 = 4;
pub const FS_MKDIR_OPERATION: u8 = 5;
pub const FS_IS_DIRECTORY_OPERATION: u8 = 6;
pub const FS_DELETE_OPERATION: u8 = 7;
pub const ROOT_OPEN_RIGHT: u64 = 1 << 0;
pub const ROOT_LIST_RIGHT: u64 = 1 << 1;
pub const ROOT_CREATE_RIGHT: u64 = 1 << 2;
pub const ROOT_NAMESPACE_RIGHTS: u64 = ROOT_OPEN_RIGHT | ROOT_LIST_RIGHT | ROOT_CREATE_RIGHT;
pub const FILE_READ_RIGHT: u64 = 1 << 0;
pub const FILE_WRITE_RIGHT: u64 = 1 << 1;

pub const OPEN_READ: u16 = 1 << 0;
pub const OPEN_WRITE: u16 = 1 << 1;
pub const OPEN_CREATE: u16 = 1 << 2;
pub const OPEN_TRUNCATE: u16 = 1 << 3;

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct FileOpenRequest {
    pub version: u16,
    pub flags: u16,
    pub path_length: u16,
    pub reserved: u16,
    pub path: [u8; 128],
    pub file_capability: u64,
}

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct FileIoRequest {
    pub version: u16,
    pub flags: u16,
    pub reserved: u32,
    pub offset: u64,
    pub buffer: u64,
    pub length: u64,
}

pub const DIRECTORY_NAME_BYTES: usize = 128;

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct NamespaceRequest {
    pub version: u16,
    pub flags: u16,
    pub path_length: u16,
    pub reserved: u16,
    pub path: [u8; 128],
    pub output: u64,
    pub output_bytes: u64,
}

#[repr(C, packed)]
#[derive(Clone, Copy)]
pub struct DirectoryRecord {
    pub name_length: u16,
    pub kind: u8,
    pub reserved: u8,
    pub size: u64,
    pub name: [u8; DIRECTORY_NAME_BYTES],
}

pub fn list(path: &str, output: &mut [u8]) -> Result<usize, &'static str> {
    let entries = crate::storage::runtime::list(path)?;
    let record_bytes = core::mem::size_of::<DirectoryRecord>();
    let count = core::cmp::min(entries.len(), output.len() / record_bytes);
    for (index, entry) in entries.into_iter().take(count).enumerate() {
        if entry.name.is_empty() || entry.name.len() > DIRECTORY_NAME_BYTES {
            return Err("file: directory name exceeds ABI limit");
        }
        let mut record = DirectoryRecord {
            name_length: entry.name.len() as u16,
            kind: entry.kind as u8,
            reserved: 0,
            size: entry.size,
            name: [0; DIRECTORY_NAME_BYTES],
        };
        record.name[..entry.name.len()].copy_from_slice(&entry.name);
        unsafe {
            core::ptr::write_unaligned(
                output.as_mut_ptr().add(index * record_bytes) as *mut DirectoryRecord,
                record,
            );
        }
    }
    Ok(count * record_bytes)
}

pub fn create_directory(path: &str) -> Result<(), &'static str> {
    crate::storage::runtime::create_directory(path)
}

pub fn delete(path: &str) -> Result<(), &'static str> {
    crate::storage::runtime::delete(path)
}

pub fn is_directory(path: &str) -> Result<bool, &'static str> {
    crate::storage::runtime::is_directory(path)
}

static ROOT_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());
static FILES: IrqSafeSpinlock<Option<ChunkedObjectArena<FileHandleObject>>> =
    IrqSafeSpinlock::new(None);

pub fn root_authority() -> &'static AuthorityRecord {
    let existing = ROOT_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_ROOT_NAMESPACE, 1);
    let leaked = Box::into_raw(Box::new(
        AuthorityRecord::new(object, PolicyId::new(0x524f_4f54_4e41_4d45).unwrap(), 1).unwrap(),
    ));
    match ROOT_AUTHORITY.compare_exchange(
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

pub fn init() {
    let mut files = FILES.lock();
    if files.is_none() {
        *files = Some(ChunkedObjectArena::new(256));
    }
}

pub unsafe fn open(
    process: TypedHandle<crate::objects::ProcessObject>,
    path: &str,
    flags: u16,
) -> Result<CapabilityToken, &'static str> {
    let known = OPEN_READ | OPEN_WRITE | OPEN_CREATE | OPEN_TRUNCATE;
    if flags & !known != 0
        || flags & (OPEN_READ | OPEN_WRITE) == 0
        || flags & OPEN_CREATE != 0 && flags & OPEN_WRITE == 0
        || flags & OPEN_TRUNCATE != 0 && flags & OPEN_WRITE == 0
    {
        return Err("file: invalid open flags");
    }
    init();
    let object =
        crate::storage::runtime::open(
            path,
            flags & OPEN_CREATE != 0,
            flags & OPEN_TRUNCATE != 0,
            flags & OPEN_WRITE != 0,
        )?;
    let handle = FILES
        .lock()
        .as_mut()
        .unwrap()
        .allocate(FileHandleObject::new(
            object,
            flags & OPEN_READ != 0,
            flags & OPEN_WRITE != 0,
        ))
        .ok_or("file: handle arena exhausted")?;
    let authority: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(
            handle.as_raw(),
            PolicyId::new(0x4649_4c45_4841_4e44).unwrap(),
            1,
        )
        .map_err(|_| "file: authority creation failed")?,
    ));
    let mut rights = 0;
    if flags & OPEN_READ != 0 {
        rights |= FILE_READ_RIGHT;
    }
    if flags & OPEN_WRITE != 0 {
        rights |= FILE_WRITE_RIGHT;
    }
    crate::process::issue_object_capability(process, Rights::from_bits(rights), authority)
}

fn resolve(
    handle: EmuruHandle,
) -> Result<(crate::storage::fs::ObjectId, bool, bool), &'static str> {
    let files = FILES.lock();
    let file = files
        .as_ref()
        .and_then(|arena| arena.get(TypedHandle::from_raw_handle(handle)))
        .ok_or("file: stale handle")?;
    if !file.active() {
        return Err("file: closed handle");
    }
    Ok((file.object, file.readable, file.writable))
}

pub fn read(handle: EmuruHandle, offset: u64, output: &mut [u8]) -> Result<usize, &'static str> {
    let (object, readable, _) = resolve(handle)?;
    if !readable {
        return Err("file: handle is not readable");
    }
    crate::storage::runtime::read_at(object, offset, output)
}

pub fn write(handle: EmuruHandle, offset: u64, input: &[u8]) -> Result<usize, &'static str> {
    let (object, _, writable) = resolve(handle)?;
    if !writable {
        return Err("file: handle is not writable");
    }
    crate::storage::runtime::write_at(object, offset, input)
}

pub fn close(handle: EmuruHandle) {
    let mut files = FILES.lock();
    if let Some(arena) = files.as_mut() {
        let _ = arena.free(TypedHandle::from_raw_handle(handle));
    }
}

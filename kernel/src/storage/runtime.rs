//! Production root ObjectFS service.
//!
//! The service mounts a supplied block object and applies the boot medium's
//! checked system package. Applications and assets are never compiled into the
//! kernel source.

use super::crypto::VolumeCrypto;
use super::fs::{FormatOptions, FsAccess, ObjectFileSystem, ObjectId, ObjectKind, RIGHT_FS_ALL};
use super::package::{SystemPackage, ENTRY_DIRECTORY, ENTRY_FILE, FLAG_SYSTEM_OWNED};
use crate::objects::{
    AuthorityRecord, BlockDeviceObject, CapabilitySpace, EmuruHandle, PolicyId, PrincipalId,
    Rights, TYPE_ID_VOLUME,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeSet;
use alloc::sync::Arc;
use alloc::vec::Vec;

/// The journal takes 16 MiB of any volume.
const JOURNAL_BLOCKS: u64 = 4096;
/// Room for a person's own files when the root lives in memory.
const RAM_ROOT_SPARE_BYTES: u64 = 32 << 20;
const ROOT_BLOCK_SIZE: u32 = 4096;
const ROOT_CONTEXT: u64 = 0x524f_4f54_4653;
const ROOT_PRINCIPAL_RAW: u64 = 0x5359_5354_454d_4653;

struct RuntimeFileSystem {
    filesystem: ObjectFileSystem,
    capabilities: CapabilitySpace<'static>,
    access: FsAccess,
    system_owned: BTreeSet<ObjectId>,
}

static ROOT: IrqSafeSpinlock<Option<RuntimeFileSystem>> = IrqSafeSpinlock::new(None);

pub fn initialize_system(package_bytes: &[u8]) -> Result<(), &'static str> {
    match unsafe { super::nvme::discover_first_namespace() } {
        Ok(namespace) => {
            let table = super::partition::discover(Arc::new(IrqSafeSpinlock::new(namespace)))
                .map_err(|_| "rootfs: NVMe partition table is invalid")?;
            let mut candidates = table
                .partitions
                .iter()
                .filter(|partition| partition.is_emuru_object_fs());
            let partition = candidates
                .next()
                .ok_or("rootfs: NVMe has no Emuru ObjectFS partition")?;
            if candidates.next().is_some() {
                return Err("rootfs: multiple Emuru root partitions require an explicit selector");
            }
            let device = table
                .open(partition, ROOT_BLOCK_SIZE, false)
                .map_err(|_| "rootfs: cannot open Emuru NVMe partition")?;
            initialize_on(device, package_bytes, "nvme/gpt")
        }
        Err(super::nvme::NvmeError::NotFound) => {
            // A live disc: everything works, nothing outlasts the power.
            let spare = package_bytes.len() as u64 + RAM_ROOT_SPARE_BYTES;
            let blocks = JOURNAL_BLOCKS + spare.div_ceil(ROOT_BLOCK_SIZE as u64);
            crate::serial_log!(
                "rootfs: no NVMe drive; root is {} MiB of memory until power-off",
                blocks * 4096 >> 20
            );
            let device = BlockDeviceObject::new_ram(ROOT_BLOCK_SIZE, blocks, false)
                .map_err(|_| "rootfs: RAM fallback allocation")?;
            initialize_on(device, package_bytes, "ram-fallback")
        }
        Err(error) => {
            crate::serial_log!("nvme: initialization failed: {:?}", error);
            Err("rootfs: NVMe initialization failed")
        }
    }
}

pub fn initialize_on(
    mut device: BlockDeviceObject,
    package_bytes: &[u8],
    transport_name: &str,
) -> Result<(), &'static str> {
    let mut root = ROOT.lock();
    if root.is_some() {
        return Ok(());
    }
    let package =
        SystemPackage::parse(package_bytes).map_err(|_| "rootfs: invalid system package")?;
    let volume = EmuruHandle::new(0x100, TYPE_ID_VOLUME, 1);
    let principal = PrincipalId::new(ROOT_PRINCIPAL_RAW).ok_or("rootfs: invalid principal")?;
    let authority: &'static AuthorityRecord = Box::leak(Box::new(
        AuthorityRecord::new(volume, PolicyId::new(0x454d_5552_5552_4f4f).unwrap(), 1)
            .map_err(|_| "rootfs: invalid authority")?,
    ));
    let capabilities = CapabilitySpace::new(4).map_err(|_| "rootfs: capspace allocation")?;
    let token = unsafe {
        capabilities
            .issue_bootstrap(
                principal,
                Rights::from_bits(RIGHT_FS_ALL),
                ROOT_CONTEXT,
                authority,
            )
            .map_err(|_| "rootfs: capability issuance")?
    };
    let access = FsAccess {
        token,
        subject: principal,
        context: ROOT_CONTEXT,
    };
    let existing =
        ObjectFileSystem::probe(&mut device).map_err(|_| "rootfs: corrupt ObjectFS superblock")?;
    let filesystem = if existing {
        ObjectFileSystem::mount(device, volume, VolumeCrypto::Disabled, 255)
            .map_err(|_| "rootfs: mount failed")?
    } else {
        ObjectFileSystem::format(
            device,
            volume,
            *b"emuru-runtime-v1",
            FormatOptions {
                journal_blocks: JOURNAL_BLOCKS,
                encrypted: false,
                max_name_bytes: 255,
            },
            VolumeCrypto::Disabled,
        )
        .map_err(|_| "rootfs: format failed")?
    };
    let mut runtime = RuntimeFileSystem {
        filesystem,
        capabilities,
        access,
        system_owned: BTreeSet::new(),
    };
    let package_updated = runtime.apply_package(package)?;
    crate::serial_log!(
        "rootfs: ObjectFS v2 on {} state={} package={:016x} package_state={} entries={} bytes={}",
        transport_name,
        if existing { "mounted" } else { "formatted" },
        package.package_id(),
        if package_updated {
            "applied"
        } else {
            "current"
        },
        package.entry_count(),
        package.encoded_size()
    );
    *root = Some(runtime);
    Ok(())
}

/// Volume statistics for `df` and the system monitor, plus the block size.
pub fn stats() -> Option<(crate::storage::fs::FsStats, u32)> {
    ROOT.lock()
        .as_ref()
        .map(|root| (root.filesystem.stats(), ROOT_BLOCK_SIZE))
}

/// fsck: (report, paths of corrupt files, paths of orphans).
pub fn check() -> Result<(crate::storage::fs::FsCheck, Vec<Vec<u8>>, Vec<Vec<u8>>), &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let report = runtime
        .filesystem
        .check(&runtime.capabilities, runtime.access)
        .map_err(|_| "rootfs: check failed")?;
    let corrupt = report
        .corrupt
        .iter()
        .map(|id| runtime.filesystem.path_of(*id))
        .collect();
    let orphans = report
        .orphans
        .iter()
        .map(|id| runtime.filesystem.path_of(*id))
        .collect();
    Ok((report, corrupt, orphans))
}

/// Defragments every multi-extent file. Returns (candidates, rewritten,
/// fragmentation before, after) where fragmentation is free-space basis points.
/// Each file is a separate transaction, so the lock is retaken per file and
/// other filesystem users interleave.
pub fn defragment_all(dry_run: bool) -> Result<(usize, usize, u32, u32), &'static str> {
    let (candidates, before) = {
        let root = ROOT.lock();
        let runtime = root.as_ref().ok_or("rootfs: unavailable")?;
        (
            runtime.filesystem.fragmented_files(),
            runtime.filesystem.stats().fragmentation,
        )
    };
    let mut rewritten = 0;
    if !dry_run {
        for id in &candidates {
            let mut root = ROOT.lock();
            let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
            if let Ok(true) =
                runtime
                    .filesystem
                    .defragment_file(&runtime.capabilities, runtime.access, *id)
            {
                rewritten += 1;
            }
        }
    }
    let after = ROOT
        .lock()
        .as_ref()
        .map(|r| r.filesystem.stats().fragmentation)
        .unwrap_or(before);
    Ok((candidates.len(), rewritten, before, after))
}

pub fn exists(path: &str) -> bool {
    ROOT.lock()
        .as_ref()
        .is_some_and(|root| root.resolve(path).is_ok())
}

pub fn read(path: &str) -> Result<Vec<u8>, &'static str> {
    let mut root = ROOT.lock();
    root.as_mut().ok_or("rootfs: unavailable")?.read_file(path)
}

pub fn write(path: &str, bytes: &[u8], create: bool) -> Result<(), &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let id = match runtime.resolve(path) {
        Ok(id) => id,
        Err(_) if create => runtime.create_file(path)?,
        Err(error) => return Err(error),
    };
    runtime
        .filesystem
        .write_file(&runtime.capabilities, runtime.access, id, bytes)
        .map_err(|_| "rootfs: write failed")
}

/// Kernel-only write that creates missing parent directories, used for the
/// broker's private store under /system/ark (never reachable from userspace).
pub fn write_private(path: &str, bytes: &[u8]) -> Result<(), &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let split = path.rfind('/').ok_or("rootfs: invalid path")?;
    let mut prefix = 0;
    while let Some(next) = path[prefix + 1..split.max(prefix + 1)].find('/') {
        prefix += 1 + next;
        runtime.ensure_directory(&path[..prefix])?;
    }
    if split > 0 {
        runtime.ensure_directory(&path[..split])?;
    }
    runtime.install_file(path, bytes)
}

pub fn open(
    path: &str,
    create: bool,
    truncate: bool,
    writable: bool,
) -> Result<ObjectId, &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let id = match runtime.resolve(path) {
        Ok(id) => {
            if writable && runtime.system_owned.contains(&id) {
                return Err("rootfs: system-owned object is read-only to this caller");
            }
            id
        }
        Err(_) if create => {
            let (parent, _) = runtime.parent_and_name(path)?;
            if runtime.system_owned.contains(&parent) {
                return Err("rootfs: cannot create inside a system-owned directory");
            }
            runtime.create_file(path)?
        }
        Err(error) => return Err(error),
    };
    if truncate {
        runtime
            .filesystem
            .write_file(&runtime.capabilities, runtime.access, id, &[])
            .map_err(|_| "rootfs: truncate failed")?;
    }
    Ok(id)
}

pub fn read_at(id: ObjectId, offset: u64, output: &mut [u8]) -> Result<usize, &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    runtime
        .filesystem
        .read_file_range(&runtime.capabilities, runtime.access, id, offset, output)
        .map_err(|_| "rootfs: ranged read failed")
}

pub fn write_at(id: ObjectId, offset: u64, input: &[u8]) -> Result<usize, &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    if runtime.system_owned.contains(&id) {
        return Err("rootfs: system-owned object write denied");
    }
    let start = usize::try_from(offset).map_err(|_| "rootfs: offset overflow")?;
    let end = start
        .checked_add(input.len())
        .ok_or("rootfs: write overflow")?;
    if end > 16 * 1024 * 1024 {
        return Err("rootfs: userspace file write limit exceeded");
    }
    runtime
        .filesystem
        .write_file_range(&runtime.capabilities, runtime.access, id, offset, input)
        .map_err(|_| "rootfs: write failed")?;
    Ok(input.len())
}

#[derive(Debug, Clone)]
pub struct RuntimeDirectoryEntry {
    pub kind: ObjectKind,
    pub name: Vec<u8>,
    pub size: u64,
}

pub fn list(path: &str) -> Result<Vec<RuntimeDirectoryEntry>, &'static str> {
    let root = ROOT.lock();
    let runtime = root.as_ref().ok_or("rootfs: unavailable")?;
    let directory = runtime.resolve(path)?;
    runtime
        .filesystem
        .list(&runtime.capabilities, runtime.access, directory)
        .map(|entries| {
            entries
                .into_iter()
                .map(|entry| RuntimeDirectoryEntry {
                    kind: entry.kind,
                    name: entry.name,
                    size: entry.size,
                })
                .collect()
        })
        .map_err(|_| "rootfs: directory listing failed")
}

pub fn create_directory(path: &str) -> Result<(), &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let (parent, _) = runtime.parent_and_name(path)?;
    if runtime.system_owned.contains(&parent) {
        return Err("rootfs: cannot create inside a system-owned directory");
    }
    runtime.create_directory(path).map(|_| ())
}

/// Removes a user-owned file or empty directory.
pub fn delete(path: &str) -> Result<(), &'static str> {
    let mut root = ROOT.lock();
    let runtime = root.as_mut().ok_or("rootfs: unavailable")?;
    let id = runtime.resolve(path)?;
    if runtime.system_owned.contains(&id) {
        return Err("rootfs: system-owned objects cannot be deleted");
    }
    runtime
        .filesystem
        .delete(&runtime.capabilities, runtime.access, id)
        .map_err(|_| "rootfs: delete failed")
}

pub fn is_directory(path: &str) -> Result<bool, &'static str> {
    let root = ROOT.lock();
    let runtime = root.as_ref().ok_or("rootfs: unavailable")?;
    let object = runtime.resolve(path)?;
    Ok(runtime
        .filesystem
        .list(&runtime.capabilities, runtime.access, object)
        .is_ok())
}

impl RuntimeFileSystem {
    fn components<'a>(path: &'a str) -> impl Iterator<Item = &'a str> {
        path.split('/').filter(|component| !component.is_empty())
    }

    fn resolve(&self, path: &str) -> Result<ObjectId, &'static str> {
        if !path.starts_with('/') {
            return Err("rootfs: path must be absolute");
        }
        let mut current = self.filesystem.root();
        for component in Self::components(path) {
            current = self
                .filesystem
                .lookup(
                    &self.capabilities,
                    self.access,
                    current,
                    component.as_bytes(),
                )
                .map_err(|_| "rootfs: object not found")?;
        }
        Ok(current)
    }

    fn parent_and_name<'a>(&self, path: &'a str) -> Result<(ObjectId, &'a str), &'static str> {
        if !path.starts_with('/') || path.ends_with('/') {
            return Err("rootfs: invalid path");
        }
        let split = path.rfind('/').ok_or("rootfs: invalid path")?;
        let name = &path[split + 1..];
        if name.is_empty() {
            return Err("rootfs: empty object name");
        }
        let parent_path = if split == 0 { "/" } else { &path[..split] };
        Ok((self.resolve(parent_path)?, name))
    }

    fn create_directory(&mut self, path: &str) -> Result<ObjectId, &'static str> {
        let (parent, name) = self.parent_and_name(path)?;
        self.filesystem
            .create(
                &self.capabilities,
                self.access,
                parent,
                name.as_bytes(),
                ObjectKind::Directory,
            )
            .map_err(|_| "rootfs: directory creation failed")
    }

    fn ensure_directory(&mut self, path: &str) -> Result<ObjectId, &'static str> {
        match self.resolve(path) {
            Ok(id) => Ok(id),
            Err(_) => self.create_directory(path),
        }
    }

    fn create_file(&mut self, path: &str) -> Result<ObjectId, &'static str> {
        let (parent, name) = self.parent_and_name(path)?;
        self.filesystem
            .create(
                &self.capabilities,
                self.access,
                parent,
                name.as_bytes(),
                ObjectKind::File,
            )
            .map_err(|_| "rootfs: file creation failed")
    }

    fn install_file(&mut self, path: &str, bytes: &[u8]) -> Result<(), &'static str> {
        let id = match self.resolve(path) {
            Ok(id) => id,
            Err(_) => self.create_file(path)?,
        };
        self.filesystem
            .write_file(&self.capabilities, self.access, id, bytes)
            .map_err(|error| {
                crate::serial_log!("rootfs: {}: {:?}", path, error);
                "rootfs: package write failed"
            })
    }

    fn read_file(&mut self, path: &str) -> Result<Vec<u8>, &'static str> {
        let id = self.resolve(path)?;
        self.filesystem
            .read_file(&self.capabilities, self.access, id)
            .map_err(|_| "rootfs: read failed")
    }

    fn apply_package(&mut self, package: SystemPackage<'_>) -> Result<bool, &'static str> {
        const MARKER: &str = "/system/.package-id";
        let expected = package.package_id().to_le_bytes();
        if self.read_file(MARKER).ok().as_deref() == Some(expected.as_slice()) {
            self.rebuild_package_ownership(package)?;
            return Ok(false);
        }

        // Ensure directory parents first, independent of manifest ordering.
        package
            .visit(|entry| {
                if entry.kind == ENTRY_DIRECTORY {
                    let mut slash = 1usize;
                    while let Some(relative) = entry.path[slash..].find('/') {
                        let end = slash + relative;
                        self.ensure_directory(&entry.path[..end])
                            .map_err(|_| super::package::PackageError::InvalidEntry)?;
                        slash = end + 1;
                    }
                    self.ensure_directory(entry.path)
                        .map_err(|_| super::package::PackageError::InvalidEntry)?;
                }
                Ok(())
            })
            .map_err(|_| "rootfs: package directory import failed")?;
        let mut total = 0usize;
        let _ = package.visit(|entry| {
            if entry.kind == ENTRY_FILE {
                total += 1;
            }
            Ok(())
        });
        let mut done = 0usize;
        crate::splash::begin();
        package
            .visit(|entry| {
                if entry.kind == ENTRY_FILE {
                    done += 1;
                    crate::splash::tick(done, total, entry.path);
                    self.install_file(entry.path, entry.data)
                        .map_err(|_| super::package::PackageError::InvalidEntry)?;
                }
                Ok(())
            })
            .map_err(|_| "rootfs: package file import failed")?;
        self.ensure_directory("/system")?;
        self.install_file(MARKER, &expected)?;
        self.rebuild_package_ownership(package)?;
        Ok(true)
    }

    fn rebuild_package_ownership(
        &mut self,
        package: SystemPackage<'_>,
    ) -> Result<(), &'static str> {
        self.system_owned.clear();
        package
            .visit(|entry| {
                if entry.flags & FLAG_SYSTEM_OWNED != 0 {
                    let id = self
                        .resolve(entry.path)
                        .map_err(|_| super::package::PackageError::InvalidEntry)?;
                    self.system_owned.insert(id);
                }
                Ok(())
            })
            .map_err(|_| "rootfs: package ownership reconstruction failed")
    }
}

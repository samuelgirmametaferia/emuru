use super::block::{BlockOperation, BlockQueue, BlockRequest};
use super::crypto::{CryptoError, CryptoProvider, VolumeCrypto};
use super::extent::{Extent, ExtentAllocator};
use super::fs::{
    CreateSpec, FormatOptions, FsAccess, FsError, ObjectFileSystem, ObjectKind, RIGHT_FS_ALL,
    RIGHT_FS_READ,
};
use crate::objects::{
    AccessDenial, AuthorityRecord, BlockDeviceObject, BlockError, BlockFault, CapabilitySpace,
    EmuruHandle, PolicyId, PrincipalId, Rights, TYPE_ID_VOLUME,
};
use crate::sync::IrqSafeSpinlock;
use alloc::sync::Arc;
use alloc::vec;

fn ieee_crc32(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &byte in bytes {
        crc ^= byte as u32;
        for _ in 0..8 {
            crc = (crc >> 1) ^ (0xedb8_8320 & 0u32.wrapping_sub(crc & 1));
        }
    }
    !crc
}

fn write_test_block(device: &mut BlockDeviceObject, lba: u64, bytes: &[u8]) {
    let generation = device.media_generation();
    device.write_blocks(generation, lba, bytes).unwrap();
}

fn partition_tests() {
    use super::partition::{
        discover, PartitionError, PartitionScheme, PartitionType, EMURU_OBJECT_FS_TYPE_GUID,
    };

    crate::serial_log!("storage partitions: MBR slice test begin");
    // MBR types are never filtered through a filesystem whitelist. An unknown
    // Linux/vendor identifier still becomes a bounded block object.
    let mut mbr_disk = BlockDeviceObject::new_ram(512, 256, false).unwrap();
    let mut mbr = vec![0u8; 512];
    mbr[446 + 4] = 0x7f;
    mbr[446 + 8..446 + 12].copy_from_slice(&16u32.to_le_bytes());
    mbr[446 + 12..446 + 16].copy_from_slice(&128u32.to_le_bytes());
    mbr[510..512].copy_from_slice(&[0x55, 0xaa]);
    write_test_block(&mut mbr_disk, 0, &mbr);
    let shared = Arc::new(IrqSafeSpinlock::new(mbr_disk));
    let table = discover(Arc::clone(&shared)).unwrap();
    assert_eq!(table.scheme, PartitionScheme::Mbr);
    assert_eq!(table.partitions.len(), 1);
    assert_eq!(table.partitions[0].partition_type, PartitionType::Mbr(0x7f));
    let mut slice = table.open(&table.partitions[0], 4096, false).unwrap();
    let slice_generation = slice.media_generation();
    slice
        .write_blocks(slice_generation, 0, &vec![0x6d; 4096])
        .unwrap();
    assert_eq!(
        slice.write_blocks(slice_generation, 16, &vec![0; 4096]),
        Err(BlockError::InvalidRange)
    );
    let mut parent_bytes = vec![0u8; 4096];
    let mut parent = shared.lock();
    let parent_generation = parent.media_generation();
    parent
        .read_blocks(parent_generation, 16, &mut parent_bytes)
        .unwrap();
    assert_eq!(parent_bytes, vec![0x6d; 4096]);
    drop(parent);
    crate::serial_log!("storage partitions: MBR slice test PASS");

    // Minimal valid GPT with one Emuru partition and one deliberately unknown
    // type. Both survive discovery exactly; primary-header corruption fails
    // closed when no valid backup is present.
    let mut gpt_disk = BlockDeviceObject::new_ram(512, 4096, false).unwrap();
    let mut protective = vec![0u8; 512];
    protective[446 + 4] = 0xee;
    protective[446 + 8..446 + 12].copy_from_slice(&1u32.to_le_bytes());
    protective[446 + 12..446 + 16].copy_from_slice(&4095u32.to_le_bytes());
    protective[510..512].copy_from_slice(&[0x55, 0xaa]);
    write_test_block(&mut gpt_disk, 0, &protective);

    let mut entries = vec![0u8; 512];
    entries[0..16].copy_from_slice(&EMURU_OBJECT_FS_TYPE_GUID);
    entries[16..32].copy_from_slice(&[0x11; 16]);
    entries[32..40].copy_from_slice(&64u64.to_le_bytes());
    entries[40..48].copy_from_slice(&255u64.to_le_bytes());
    let unknown_guid = [0xa5; 16];
    entries[128..144].copy_from_slice(&unknown_guid);
    entries[144..160].copy_from_slice(&[0x22; 16]);
    entries[160..168].copy_from_slice(&256u64.to_le_bytes());
    entries[168..176].copy_from_slice(&319u64.to_le_bytes());
    write_test_block(&mut gpt_disk, 2, &entries);

    let mut header = vec![0u8; 512];
    header[0..8].copy_from_slice(b"EFI PART");
    header[8..12].copy_from_slice(&0x0001_0000u32.to_le_bytes());
    header[12..16].copy_from_slice(&92u32.to_le_bytes());
    header[24..32].copy_from_slice(&1u64.to_le_bytes());
    header[32..40].copy_from_slice(&4095u64.to_le_bytes());
    header[40..48].copy_from_slice(&34u64.to_le_bytes());
    header[48..56].copy_from_slice(&4062u64.to_le_bytes());
    header[56..72].copy_from_slice(&[0x33; 16]);
    header[72..80].copy_from_slice(&2u64.to_le_bytes());
    header[80..84].copy_from_slice(&4u32.to_le_bytes());
    header[84..88].copy_from_slice(&128u32.to_le_bytes());
    header[88..92].copy_from_slice(&ieee_crc32(&entries).to_le_bytes());
    let header_crc = ieee_crc32(&header[..92]);
    header[16..20].copy_from_slice(&header_crc.to_le_bytes());
    write_test_block(&mut gpt_disk, 1, &header);

    let gpt_shared = Arc::new(IrqSafeSpinlock::new(gpt_disk));
    crate::serial_log!("storage partitions: GPT discovery begin");
    let table = discover(Arc::clone(&gpt_shared)).unwrap();
    assert_eq!(table.scheme, PartitionScheme::Gpt);
    assert_eq!(table.partitions.len(), 2);
    assert!(table.partitions[0].is_emuru_object_fs());
    assert_eq!(
        table.partitions[1].partition_type,
        PartitionType::Gpt(unknown_guid)
    );
    let mut bad = header;
    bad[40] ^= 1;
    {
        let mut disk = gpt_shared.lock();
        write_test_block(&mut disk, 1, &bad);
    }
    assert_eq!(
        discover(gpt_shared).err(),
        Some(PartitionError::CorruptTable)
    );
    crate::serial_log!("storage partitions: GPT discovery PASS");
}

unsafe fn test_seal(
    _context: *mut (),
    nonce: &[u8; 24],
    associated_data: &[u8; 32],
    plaintext: &[u8],
    ciphertext: &mut [u8],
    tag: &mut [u8; 16],
) -> Result<(), CryptoError> {
    for (index, (source, destination)) in plaintext.iter().zip(ciphertext.iter_mut()).enumerate() {
        *destination = *source ^ 0xa5 ^ nonce[index % nonce.len()];
    }
    let checksum = super::checksum::crc32c(ciphertext)
        ^ super::checksum::crc32c(nonce)
        ^ super::checksum::crc32c(associated_data);
    for chunk in tag.chunks_exact_mut(4) {
        chunk.copy_from_slice(&checksum.to_le_bytes());
    }
    Ok(())
}

unsafe fn test_open(
    _context: *mut (),
    nonce: &[u8; 24],
    associated_data: &[u8; 32],
    ciphertext: &[u8],
    tag: &[u8; 16],
    plaintext: &mut [u8],
) -> Result<(), CryptoError> {
    let mut expected = [0u8; 16];
    let checksum = super::checksum::crc32c(ciphertext)
        ^ super::checksum::crc32c(nonce)
        ^ super::checksum::crc32c(associated_data);
    for chunk in expected.chunks_exact_mut(4) {
        chunk.copy_from_slice(&checksum.to_le_bytes());
    }
    if &expected != tag {
        return Err(CryptoError::AuthenticationFailed);
    }
    for (index, (source, destination)) in ciphertext.iter().zip(plaintext.iter_mut()).enumerate() {
        *destination = *source ^ 0xa5 ^ nonce[index % nonce.len()];
    }
    Ok(())
}

fn test_crypto() -> VolumeCrypto {
    // This reversible provider exists only to exercise the provider ABI. It is
    // intentionally not exported and is not a production cryptographic cipher.
    VolumeCrypto::Unlocked(CryptoProvider {
        context: core::ptr::null_mut(),
        seal: test_seal,
        open: test_open,
    })
}

pub unsafe fn run() {
    super::checksum::self_test().expect("crc32c self-test");
    crate::serial_log!("storage: crc32c PASS (tables + hardware agree with the bitwise reference)");
    crate::serial_log!("storage self-tests: begin");
    partition_tests();
    crate::serial_log!("storage self-tests: partition suite PASS");
    assert!(super::runtime::open("/system/console", false, false, true).is_err());
    let user_file =
        super::runtime::open("/home/system/storage-authority-test", true, false, true).unwrap();
    super::runtime::write_at(user_file, 0, b"user-owned").unwrap();
    let mut authority_readback = [0u8; 10];
    assert_eq!(
        super::runtime::read_at(user_file, 0, &mut authority_readback).unwrap(),
        authority_readback.len()
    );
    assert_eq!(&authority_readback, b"user-owned");
    crate::serial_log!("storage package authority: PASS (system deny, user-home write)");
    // Bounded queue ordering, durable barriers, range validation, fault
    // propagation, and removable-media stale request rejection.
    let mut device = BlockDeviceObject::new_ram(512, 128, true).unwrap();
    let generation = device.media_generation();
    let mut queue = BlockQueue::new(4).unwrap();
    let payload = vec![0x5a; 512];
    queue
        .submit(BlockRequest {
            id: 1,
            operation: BlockOperation::Write,
            media_generation: generation,
            lba: 7,
            block_count: 1,
            buffer: payload.clone(),
        })
        .unwrap();
    queue
        .submit(BlockRequest {
            id: 2,
            operation: BlockOperation::Flush,
            media_generation: generation,
            lba: 0,
            block_count: 0,
            buffer: vec![],
        })
        .unwrap();
    queue.process_all(&mut device);
    assert!(queue.take_completion(1).unwrap().result.unwrap() > 0);
    let durable = queue.take_completion(2).unwrap().result.unwrap();
    assert_eq!(durable, device.completed_write_sequence());
    let mut readback = vec![0u8; 512];
    device.read_blocks(generation, 7, &mut readback).unwrap();
    assert_eq!(readback, payload);
    device.inject_fault(BlockFault::FailNextRead);
    assert_eq!(
        device.read_blocks(generation, 7, &mut readback),
        Err(BlockError::InjectedFailure)
    );
    device.replace_media().unwrap();
    assert_eq!(
        device.read_blocks(generation, 7, &mut readback),
        Err(BlockError::MediaChanged)
    );

    // A sparse allocator represents 256 TiB with two tree entries rather than
    // allocating a bitmap proportional to capacity.
    const BLOCKS_256_TIB: u64 = (256u64 * 1024 * 1024 * 1024 * 1024) / 4096;
    let mut huge = ExtentAllocator::new(1024, BLOCKS_256_TIB).unwrap();
    let high = Extent {
        start: 1024 + BLOCKS_256_TIB - 4096,
        blocks: 4096,
    };
    huge.reserve(high).unwrap();
    assert_eq!(huge.free_extent_count(), 1);
    huge.release(high).unwrap();
    assert_eq!(huge.free_blocks(), BLOCKS_256_TIB);

    // Construct real free-space fragmentation and prove that online defrag
    // publishes a contiguous replacement without changing file contents.
    let defrag_handle = EmuruHandle::new(2, TYPE_ID_VOLUME, 1);
    let defrag_authority = AuthorityRecord::new(
        defrag_handle,
        PolicyId::new(0x4445_4652_4147_4653).unwrap(),
        1,
    )
    .unwrap();
    let defrag_caps = CapabilitySpace::new(1).unwrap();
    let defrag_token = defrag_caps
        .issue_bootstrap(
            PrincipalId::new(0x9002).unwrap(),
            Rights::from_bits(RIGHT_FS_ALL),
            7,
            &defrag_authority,
        )
        .unwrap();
    let defrag_access = FsAccess {
        token: defrag_token,
        subject: PrincipalId::new(0x9002).unwrap(),
        context: 7,
    };
    let mut fragmented = ObjectFileSystem::format(
        BlockDeviceObject::new_ram(4096, 96, false).unwrap(),
        defrag_handle,
        *b"emuru-defrag-v1!",
        FormatOptions {
            journal_blocks: 24,
            encrypted: false,
            max_name_bytes: 255,
        },
        VolumeCrypto::Disabled,
    )
    .unwrap();
    let root = fragmented.root();
    let mut files = [super::fs::ObjectId::ROOT; 4];
    for (index, name) in [b"a".as_slice(), b"b", b"c", b"d"].iter().enumerate() {
        files[index] = fragmented
            .create(&defrag_caps, defrag_access, root, name, ObjectKind::File)
            .unwrap();
        let blocks = if index == 3 { 20 } else { 10 };
        fragmented
            .write_file(
                &defrag_caps,
                defrag_access,
                files[index],
                &vec![index as u8 + 1; blocks * 4096],
            )
            .unwrap();
    }
    fragmented
        .delete(&defrag_caps, defrag_access, files[0])
        .unwrap();
    fragmented
        .delete(&defrag_caps, defrag_access, files[2])
        .unwrap();
    let fragmented_file = fragmented
        .create(
            &defrag_caps,
            defrag_access,
            root,
            b"fragmented",
            ObjectKind::File,
        )
        .unwrap();
    let fragmented_data = vec![0x77; 25 * 4096];
    fragmented
        .write_file(
            &defrag_caps,
            defrag_access,
            fragmented_file,
            &fragmented_data,
        )
        .unwrap();
    fragmented
        .delete(&defrag_caps, defrag_access, files[3])
        .unwrap();
    assert!(fragmented
        .defragment_file(&defrag_caps, defrag_access, fragmented_file)
        .unwrap());
    assert_eq!(
        fragmented
            .read_file(&defrag_caps, defrag_access, fragmented_file)
            .unwrap(),
        fragmented_data
    );
    drop(fragmented);

    // Capability-secured object filesystem, reflink COW, metadata-only move,
    // checksummed data, encrypted remount, and stale/wrong-right denial.
    let volume_handle = EmuruHandle::new(1, TYPE_ID_VOLUME, 1);
    let authority = AuthorityRecord::new(
        volume_handle,
        PolicyId::new(0x454d_5552_5546_5331).unwrap(),
        1,
    )
    .unwrap();
    let principal = PrincipalId::new(0x9001).unwrap();
    let capabilities = CapabilitySpace::new(4).unwrap();
    let full_token = capabilities
        .issue_bootstrap(
            principal,
            Rights::from_bits(RIGHT_FS_ALL),
            0xfeed,
            &authority,
        )
        .unwrap();
    let read_token = capabilities
        .issue_bootstrap(
            principal,
            Rights::from_bits(RIGHT_FS_READ),
            0xfeed,
            &authority,
        )
        .unwrap();
    let full = FsAccess {
        token: full_token,
        subject: principal,
        context: 0xfeed,
    };
    let read = FsAccess {
        token: read_token,
        subject: principal,
        context: 0xfeed,
    };

    let fs_device = BlockDeviceObject::new_ram(4096, 256, false).unwrap();
    let crypto = test_crypto();
    let mut filesystem = ObjectFileSystem::format(
        fs_device,
        volume_handle,
        *b"emuru-fs-test-v1",
        FormatOptions {
            journal_blocks: 64,
            encrypted: true,
            max_name_bytes: 255,
        },
        crypto,
    )
    .unwrap();
    let models = filesystem
        .create(
            &capabilities,
            full,
            filesystem.root(),
            b"models",
            ObjectKind::Directory,
        )
        .unwrap();
    let weights = filesystem
        .create(
            &capabilities,
            full,
            models,
            b"vision.weights",
            ObjectKind::File,
        )
        .unwrap();
    let data = b"large model extents remain copy-on-write and checksummed";
    filesystem
        .write_file(&capabilities, full, weights, data)
        .unwrap();
    let mut ranged = [0u8; 11];
    assert_eq!(
        filesystem
            .read_file_range(&capabilities, read, weights, 6, &mut ranged)
            .unwrap(),
        ranged.len()
    );
    assert_eq!(&ranged, &data[6..17]);
    assert_eq!(
        filesystem.move_object(&capabilities, full, models, models, b"cycle"),
        Err(FsError::InvalidMove)
    );
    let clone = filesystem
        .clone_file(&capabilities, full, weights, models, b"vision.snapshot")
        .unwrap();
    filesystem
        .write_file(&capabilities, full, weights, b"new model generation")
        .unwrap();
    assert_eq!(
        filesystem.read_file(&capabilities, read, clone).unwrap(),
        data
    );
    filesystem
        .move_object(&capabilities, full, clone, filesystem.root(), b"snapshot")
        .unwrap();
    assert_eq!(
        filesystem
            .lookup(&capabilities, read, filesystem.root(), b"snapshot")
            .unwrap(),
        clone
    );
    assert_eq!(
        filesystem.write_file(&capabilities, read, weights, b"denied"),
        Err(FsError::Denied(AccessDenial::MissingRights))
    );

    // Ranged writes: appends, overwrites and a gap past the end, checked
    // against a byte model. Only touched blocks are rewritten; mount below
    // re-validates that the extents still cover exactly the blocks.
    let log = filesystem
        .create(&capabilities, full, models, b"append.log", ObjectKind::File)
        .unwrap();
    let mut model: alloc::vec::Vec<u8> = alloc::vec::Vec::new();
    let mut put = |fs: &mut ObjectFileSystem,
                   model: &mut alloc::vec::Vec<u8>,
                   offset: usize,
                   bytes: &[u8]| {
        fs.write_file_range(&capabilities, full, log, offset as u64, bytes)
            .unwrap();
        if model.len() < offset + bytes.len() {
            model.resize(offset + bytes.len(), 0);
        }
        model[offset..offset + bytes.len()].copy_from_slice(bytes);
    };
    for round in 0..40usize {
        let chunk: alloc::vec::Vec<u8> = (0..(97 + round * 31))
            .map(|i| (i * 7 + round) as u8)
            .collect();
        let at = model.len();
        put(&mut filesystem, &mut model, at, &chunk);
    }
    put(&mut filesystem, &mut model, 1000, &[0xab; 3000]);
    put(&mut filesystem, &mut model, 5, b"head");
    let past = model.len() + 5000;
    put(&mut filesystem, &mut model, past, b"after a gap");
    assert_eq!(
        filesystem.read_file(&capabilities, read, log).unwrap(),
        model
    );
    // A reflink clone shares extents: the ranged write must not disturb it.
    let log_clone = filesystem
        .clone_file(&capabilities, full, log, models, b"append.snapshot")
        .unwrap();
    let frozen = model.clone();
    put(&mut filesystem, &mut model, 700, b"changed after clone");
    assert_eq!(
        filesystem
            .read_file(&capabilities, read, log_clone)
            .unwrap(),
        frozen
    );
    assert_eq!(
        filesystem.read_file(&capabilities, read, log).unwrap(),
        model
    );
    let log_model = model;

    let transaction_before_batch = filesystem.stats().transaction;
    let batch = [
        CreateSpec {
            parent: models,
            name: b"tokenizer",
            kind: ObjectKind::File,
        },
        CreateSpec {
            parent: models,
            name: b"labels",
            kind: ObjectKind::File,
        },
        CreateSpec {
            parent: models,
            name: b"config",
            kind: ObjectKind::File,
        },
    ];
    assert_eq!(
        filesystem.create_many(&capabilities, full, &batch, 1),
        Err(FsError::TransactionLimit)
    );
    let batch_ids = filesystem
        .create_many(&capabilities, full, &batch, 4096)
        .unwrap();
    assert_eq!(batch_ids.len(), batch.len());
    assert_eq!(filesystem.stats().transaction, transaction_before_batch + 1);

    // Repeatedly wrap the active journal. Each wrap must atomically checkpoint
    // into the other bank instead of returning JournalFull.
    let mut newest_weights = vec![];
    for generation in 0..80u32 {
        newest_weights = generation.to_le_bytes().repeat(32);
        filesystem
            .write_file(&capabilities, full, weights, &newest_weights)
            .unwrap();
    }
    let wrapped = filesystem.stats();
    assert!(wrapped.checkpoints >= 2);
    assert!(wrapped.log_blocks_used <= wrapped.log_blocks_total);

    let before = filesystem.stats();
    let mut device = filesystem.into_device();
    // Model a torn checkpoint write in the inactive bank. Neither current
    // superblock references these bytes, so recovery must ignore them.
    let inactive_bank = before.active_journal_bank ^ 1;
    let inactive_start = 2 + inactive_bank as u64 * before.log_blocks_total;
    let media_generation = device.media_generation();
    device
        .write_blocks(media_generation, inactive_start, &vec![0xcc; 4096])
        .unwrap();
    device.flush(media_generation).unwrap();
    let mut mounted = ObjectFileSystem::mount(device, volume_handle, crypto, 255).unwrap();
    assert_eq!(mounted.stats().transaction, before.transaction);
    assert_eq!(mounted.read_file(&capabilities, read, clone).unwrap(), data);
    assert_eq!(
        mounted.read_file(&capabilities, read, log).unwrap(),
        log_model
    );
    assert_eq!(
        mounted.read_file(&capabilities, read, log_clone).unwrap(),
        frozen
    );
    assert_eq!(
        mounted.read_file(&capabilities, read, weights).unwrap(),
        newest_weights
    );
    assert!(matches!(
        ObjectFileSystem::mount(
            mounted.into_device(),
            volume_handle,
            VolumeCrypto::Locked,
            255,
        ),
        Err(FsError::EncryptionMismatch)
    ));

    crate::serial_log!(
        "Emuru object filesystem: PASS (256-TiB geometry, queues, barriers, caps, COW, reflink, move, checksums, encryption, dual-bank checkpoints, group commit, ranged writes, recovery)"
    );
}

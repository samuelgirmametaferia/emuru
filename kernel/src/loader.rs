//! Minimal, deterministic ring-3 flat-image loader.
//!
//! This is the first real application loader boundary: code, data, and stack
//! receive separate page permissions, all pages are zeroed by the address-space
//! object, and the process enters through the normal syscall/interrupt path.

use crate::interrupts::gdt::{USER_CODE_SELECTOR, USER_DATA_SELECTOR};
use crate::objects::{CpuContext, UserAccess, USER_ADDRESS_BASE};
use crate::process::CreatedProcess;

pub const IMAGE_CODE_ADDRESS: u64 = USER_ADDRESS_BASE + 0x0100_0000;
pub const IMAGE_DATA_ADDRESS: u64 = USER_ADDRESS_BASE + 0x0120_0000;
/// Stack and bootstrap live 8 GiB above the image so large ELF data/BSS
/// segments can never collide with them.
pub const IMAGE_STACK_ADDRESS: u64 = USER_ADDRESS_BASE + 0x2_0000_0000;
pub const IMAGE_BOOTSTRAP_ADDRESS: u64 = USER_ADDRESS_BASE + 0x2_1000_0000;
const PAGE_SIZE: usize = 4096;
const MAX_ELF_SEGMENT_BYTES: u64 = 256 * 1024 * 1024;

pub struct FlatImage<'a> {
    pub code: &'a [u8],
    pub data: &'a [u8],
    pub entry_offset: usize,
    pub stack_pages: usize,
}

#[derive(Debug, Clone, Copy)]
pub struct LoadedProcess {
    pub created: CreatedProcess,
    pub entry: u64,
    pub stack_top: u64,
    pub data_address: u64,
    pub initial_argument: u64,
}

#[derive(Debug, Clone, Copy)]
pub struct SpawnedProcess {
    pub created: CreatedProcess,
    pub thread: crate::objects::TypedHandle<crate::objects::Task>,
    pub tid: u64,
}

pub unsafe fn load(
    created: CreatedProcess,
    image: FlatImage<'_>,
) -> Result<LoadedProcess, &'static str> {
    if image.code.is_empty()
        || image.data.is_empty()
        || image.entry_offset >= image.code.len()
        || image.stack_pages == 0
        || image.stack_pages > 64
    {
        return Err("loader: invalid flat image");
    }
    let code_pages = pages_for(image.code.len())?;
    let data_pages = pages_for(image.data.len())?;
    crate::process::with_address_space_mut(created.address_space, |space| {
        for page in 0..code_pages {
            space.map_new_user_page(IMAGE_CODE_ADDRESS + (page * PAGE_SIZE) as u64, false, true)?;
        }
        for page in 0..data_pages {
            space.map_new_user_page(IMAGE_DATA_ADDRESS + (page * PAGE_SIZE) as u64, true, false)?;
        }
        for page in 0..image.stack_pages {
            space.map_new_user_page(
                IMAGE_STACK_ADDRESS + (page * PAGE_SIZE) as u64,
                true,
                false,
            )?;
        }
        copy_into_mapping(space, IMAGE_CODE_ADDRESS, image.code)?;
        copy_into_mapping(space, IMAGE_DATA_ADDRESS, image.data)?;
        Ok::<(), &'static str>(())
    })
    .ok_or("loader: address-space object disappeared")??;

    Ok(LoadedProcess {
        created,
        entry: IMAGE_CODE_ADDRESS + image.entry_offset as u64,
        stack_top: IMAGE_STACK_ADDRESS + (image.stack_pages * PAGE_SIZE) as u64 - 16,
        data_address: IMAGE_DATA_ADDRESS,
        initial_argument: 0,
    })
}

/// Loads a statically linked ELF64 executable. Every PT_LOAD segment receives
/// exactly the permissions declared in its program header, with W+X rejected.
/// A one-page bootstrap record is mapped separately and passed in RDI.
pub unsafe fn load_elf(
    created: CreatedProcess,
    image: &[u8],
    stack_pages: usize,
    bootstrap: &[u8],
) -> Result<LoadedProcess, &'static str> {
    if image.len() < 64
        || &image[0..4] != b"\x7fELF"
        || image[4] != 2
        || image[5] != 1
        || read_u16(image, 16)? != 2
        || read_u16(image, 18)? != 0x3e
        || read_u32(image, 20)? != 1
        || stack_pages == 0
        || stack_pages > 64
        || bootstrap.is_empty()
        || bootstrap.len() > PAGE_SIZE
    {
        return Err("loader: invalid ELF64 image");
    }
    let entry = read_u64(image, 24)?;
    let program_offset = usize::try_from(read_u64(image, 32)?)
        .map_err(|_| "loader: program-header offset overflow")?;
    let program_size = read_u16(image, 54)? as usize;
    let program_count = read_u16(image, 56)? as usize;
    if program_size < 56 || program_count == 0 || program_count > 64 {
        return Err("loader: invalid program-header table");
    }
    let table_end = program_offset
        .checked_add(
            program_size
                .checked_mul(program_count)
                .ok_or("loader: program-header table overflow")?,
        )
        .ok_or("loader: program-header table overflow")?;
    if table_end > image.len() {
        return Err("loader: truncated program-header table");
    }

    crate::process::with_address_space_mut(created.address_space, |space| {
        let mut load_segments = 0usize;
        for index in 0..program_count {
            let header = program_offset + index * program_size;
            if read_u32(image, header)? != 1 {
                continue;
            }
            load_segments += 1;
            let flags = read_u32(image, header + 4)?;
            let file_offset = read_u64(image, header + 8)?;
            let virtual_address = read_u64(image, header + 16)?;
            let file_size = read_u64(image, header + 32)?;
            let memory_size = read_u64(image, header + 40)?;
            if memory_size == 0
                || memory_size > MAX_ELF_SEGMENT_BYTES
                || file_size > memory_size
                || flags & 2 != 0 && flags & 1 != 0
            {
                return Err("loader: invalid or writable-executable ELF segment");
            }
            let file_start =
                usize::try_from(file_offset).map_err(|_| "loader: ELF file offset overflow")?;
            let file_length =
                usize::try_from(file_size).map_err(|_| "loader: ELF file size overflow")?;
            let file_end = file_start
                .checked_add(file_length)
                .ok_or("loader: ELF segment overflow")?;
            if file_end > image.len()
                || !space.contains_range(
                    virtual_address,
                    usize::try_from(memory_size).map_err(|_| "loader: ELF memory overflow")?,
                )
            {
                return Err("loader: ELF segment outside image or user window");
            }
            let page_start = virtual_address & !((PAGE_SIZE as u64) - 1);
            let page_end = virtual_address
                .checked_add(memory_size)
                .and_then(|end| end.checked_add(PAGE_SIZE as u64 - 1))
                .map(|end| end & !((PAGE_SIZE as u64) - 1))
                .ok_or("loader: ELF mapping overflow")?;
            let mut page = page_start;
            while page < page_end {
                space.map_new_user_page(page, flags & 2 != 0, flags & 1 != 0)?;
                page += PAGE_SIZE as u64;
            }
            if file_length != 0 {
                copy_into_mapping(space, virtual_address, &image[file_start..file_end])?;
            }
        }
        if load_segments == 0 {
            return Err("loader: ELF has no loadable segments");
        }
        if space.translate_user(entry, UserAccess::Execute).is_none() {
            return Err("loader: ELF entry is not executable");
        }
        for page in 0..stack_pages {
            space.map_new_user_page(
                IMAGE_STACK_ADDRESS + (page * PAGE_SIZE) as u64,
                true,
                false,
            )?;
        }
        space.map_new_user_page(IMAGE_BOOTSTRAP_ADDRESS, true, false)?;
        copy_into_mapping(space, IMAGE_BOOTSTRAP_ADDRESS, bootstrap)?;
        Ok::<(), &'static str>(())
    })
    .ok_or("loader: address-space object disappeared")??;

    Ok(LoadedProcess {
        created,
        entry,
        // SysV functions enter with RSP = 8 (mod 16), as if called normally.
        stack_top: IMAGE_STACK_ADDRESS + (stack_pages * PAGE_SIZE) as u64 - 8,
        data_address: 0,
        initial_argument: IMAGE_BOOTSTRAP_ADDRESS,
    })
}

pub unsafe fn run(loaded: LoadedProcess) -> u64 {
    let mut kernel_cr3: u64;
    core::arch::asm!("mov {}, cr3", out(reg) kernel_cr3, options(nomem, nostack, preserves_flags));
    let cpu = crate::scheduler::percpu::cpu_id();
    crate::process::set_current(cpu, Some(loaded.created.process));
    crate::process::mark_running();
    crate::interrupts::gdt::set_rsp0(cpu, 0);
    crate::process::with_address_space_mut(loaded.created.address_space, |space| space.switch_to())
        .expect("loader: address-space switch failed");
    let context = CpuContext {
        rip: loaded.entry,
        cs: USER_CODE_SELECTOR as u64,
        rflags: 0x202,
        rsp: loaded.stack_top,
        ss: USER_DATA_SELECTOR as u64,
        rdi: loaded.initial_argument,
        ..CpuContext::default()
    };
    let result = crate::interrupts::syscall::enter_user(&context);
    crate::scheduler::pcid::switch_to(kernel_cr3);
    crate::process::set_current(cpu, None);
    crate::serial_log!(
        "loader: pid={} returned {:#x} from ring 3",
        loaded.created.pid,
        result
    );
    result
}

/// Converts a loaded address space into a genuinely schedulable ring-3 thread.
/// Unlike `run`, this never installs a synchronous recovery trampoline: timer,
/// syscall, and fault returns all pass through the normal scheduler context.
pub unsafe fn spawn(loaded: LoadedProcess, priority: u8) -> Result<SpawnedProcess, &'static str> {
    const KERNEL_STACK_BYTES: usize = 32 * 1024;
    let root = crate::process::address_space_root(loaded.created.address_space)
        .ok_or("loader: spawned address space disappeared")?;
    let tid = crate::process::allocate_thread_id(loaded.created.process)?;
    let mut task =
        crate::objects::Task::new(loaded.entry, loaded.stack_top, root, 0, priority, true);
    task.make_best_effort(priority);
    task.context.rdi = loaded.initial_argument;
    task.bind_user_process(loaded.created.process.as_raw(), tid, KERNEL_STACK_BYTES)?;
    let thread = crate::scheduler::allocate_task(task).ok_or("loader: task arena exhausted")?;
    crate::process::bind_main_thread(loaded.created.process, thread.as_raw())?;
    crate::scheduler::start_task(thread.as_raw());
    Ok(SpawnedProcess {
        created: loaded.created,
        thread,
        tid,
    })
}

fn read_u16(bytes: &[u8], offset: usize) -> Result<u16, &'static str> {
    let raw = bytes
        .get(offset..offset + 2)
        .ok_or("loader: truncated ELF")?;
    Ok(u16::from_le_bytes([raw[0], raw[1]]))
}

fn read_u32(bytes: &[u8], offset: usize) -> Result<u32, &'static str> {
    let raw = bytes
        .get(offset..offset + 4)
        .ok_or("loader: truncated ELF")?;
    Ok(u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]))
}

fn read_u64(bytes: &[u8], offset: usize) -> Result<u64, &'static str> {
    let raw = bytes
        .get(offset..offset + 8)
        .ok_or("loader: truncated ELF")?;
    Ok(u64::from_le_bytes([
        raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
    ]))
}

fn pages_for(length: usize) -> Result<usize, &'static str> {
    length
        .checked_add(PAGE_SIZE - 1)
        .map(|length| length / PAGE_SIZE)
        .ok_or("loader: image size overflow")
}

unsafe fn copy_into_mapping(
    space: &crate::objects::AddressSpaceObject,
    destination: u64,
    source: &[u8],
) -> Result<(), &'static str> {
    let hhdm = crate::memory::vmm::get_hhdm_offset();
    let mut copied = 0usize;
    while copied < source.len() {
        let virtual_address = destination + copied as u64;
        let physical = space
            .translate_user(virtual_address, UserAccess::Read)
            .ok_or("loader: mapped page disappeared")?;
        let page_remaining = PAGE_SIZE - (virtual_address as usize & (PAGE_SIZE - 1));
        let count = core::cmp::min(page_remaining, source.len() - copied);
        core::ptr::copy_nonoverlapping(
            source.as_ptr().add(copied),
            (hhdm + physical) as *mut u8,
            count,
        );
        copied += count;
    }
    Ok(())
}

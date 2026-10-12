//! Checked transfers across the kernel/user trust boundary.
//!
//! User virtual addresses are never dereferenced by the kernel.  The complete
//! range is validated first, then each page is accessed through the HHDM.

use crate::objects::{AddressSpaceObject, UserAccess};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UserCopyError {
    EmptyRange,
    RangeOverflow,
    OutsideUserWindow,
    Unmapped,
    PermissionDenied,
}

#[inline]
fn checked_end(address: u64, length: usize) -> Result<u64, UserCopyError> {
    if length == 0 {
        return Err(UserCopyError::EmptyRange);
    }
    address
        .checked_add(length as u64)
        .filter(|end| *end > address)
        .ok_or(UserCopyError::RangeOverflow)
}

/// Validates every page before any byte is copied.  This prevents a malformed
/// cross-page request from causing a partial write before its bad page is found.
pub fn validate_user_range(
    space: &AddressSpaceObject,
    address: u64,
    length: usize,
    access: UserAccess,
) -> Result<(), UserCopyError> {
    let end = checked_end(address, length)?;
    if !space.contains_range(address, length) {
        return Err(UserCopyError::OutsideUserWindow);
    }
    let mut cursor = address;
    while cursor < end {
        // SAFETY: translate_user only walks page tables owned by `space`.
        if unsafe { space.translate_user(cursor, access) }.is_none() {
            return Err(match access {
                UserAccess::Write => UserCopyError::PermissionDenied,
                _ => UserCopyError::Unmapped,
            });
        }
        let next_page = (cursor | 0xfff).saturating_add(1);
        cursor = core::cmp::min(next_page, end);
    }
    // Stop speculative execution from reaching the copy before validation.
    unsafe {
        core::arch::asm!("lfence", options(nostack, preserves_flags));
    }
    Ok(())
}

pub fn copy_from_user(
    space: &AddressSpaceObject,
    destination: &mut [u8],
    user_address: u64,
) -> Result<(), UserCopyError> {
    validate_user_range(space, user_address, destination.len(), UserAccess::Read)?;
    copy_pages(
        space,
        destination.as_mut_ptr(),
        user_address,
        destination.len(),
        false,
    )
}

pub fn copy_to_user(
    space: &AddressSpaceObject,
    user_address: u64,
    source: &[u8],
) -> Result<(), UserCopyError> {
    validate_user_range(space, user_address, source.len(), UserAccess::Write)?;
    copy_pages(
        space,
        source.as_ptr() as *mut u8,
        user_address,
        source.len(),
        true,
    )
}

fn copy_pages(
    space: &AddressSpaceObject,
    kernel_pointer: *mut u8,
    user_address: u64,
    length: usize,
    to_user: bool,
) -> Result<(), UserCopyError> {
    let hhdm = crate::memory::vmm::get_hhdm_offset();
    let mut copied = 0usize;
    while copied < length {
        let virtual_address = user_address + copied as u64;
        let access = if to_user {
            UserAccess::Write
        } else {
            UserAccess::Read
        };
        // The range was preflighted; a concurrent unmap is not currently
        // possible because address-space mutation is serialized by its arena.
        let physical = unsafe { space.translate_user(virtual_address, access) }
            .ok_or(UserCopyError::Unmapped)?;
        let page_remaining = 0x1000usize - (virtual_address as usize & 0xfff);
        let count = core::cmp::min(page_remaining, length - copied);
        unsafe {
            let mapped = (hhdm + physical) as *mut u8;
            if to_user {
                core::ptr::copy_nonoverlapping(kernel_pointer.add(copied), mapped, count);
            } else {
                core::ptr::copy_nonoverlapping(mapped, kernel_pointer.add(copied), count);
            }
        }
        copied += count;
    }
    Ok(())
}

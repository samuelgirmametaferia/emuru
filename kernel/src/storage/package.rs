//! Checked, disk-carried system package format.

use super::checksum::crc32c;

const MAGIC: &[u8; 8] = b"EMUPKG01";
const VERSION: u32 = 1;
const HEADER_SIZE: usize = 64;
const ENTRY_HEADER_SIZE: usize = 32;
const MAX_ENTRIES: u32 = 4096;
const MAX_PACKAGE_BYTES: usize = 256 * 1024 * 1024;

pub const ENTRY_DIRECTORY: u8 = 1;
pub const ENTRY_FILE: u8 = 2;
pub const FLAG_EXECUTABLE: u8 = 1 << 0;
pub const FLAG_SYSTEM_OWNED: u8 = 1 << 1;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PackageError {
    InvalidHeader,
    UnsupportedVersion,
    InvalidChecksum,
    InvalidEntry,
    InvalidPath,
    DuplicatePath,
    TooLarge,
}

#[derive(Debug, Clone, Copy)]
pub struct PackageEntry<'a> {
    pub path: &'a str,
    pub kind: u8,
    pub flags: u8,
    pub mode: u32,
    pub data: &'a [u8],
}

#[derive(Debug, Clone, Copy)]
pub struct SystemPackage<'a> {
    bytes: &'a [u8],
    payload: &'a [u8],
    package_id: u64,
    entry_count: u32,
}

impl<'a> SystemPackage<'a> {
    pub fn parse(bytes: &'a [u8]) -> Result<Self, PackageError> {
        if bytes.len() < HEADER_SIZE || bytes.len() > MAX_PACKAGE_BYTES || &bytes[0..8] != MAGIC {
            return Err(PackageError::InvalidHeader);
        }
        if read_u32(bytes, 8)? != VERSION {
            return Err(PackageError::UnsupportedVersion);
        }
        if read_u32(bytes, 12)? as usize != HEADER_SIZE
            || read_u32(bytes, 20)? != 0
            || bytes[48..64].iter().any(|byte| *byte != 0)
        {
            return Err(PackageError::InvalidHeader);
        }
        let entry_count = read_u32(bytes, 16)?;
        if entry_count > MAX_ENTRIES {
            return Err(PackageError::TooLarge);
        }
        let payload_size = usize::try_from(read_u64(bytes, 32)?)
            .map_err(|_| PackageError::TooLarge)?;
        if payload_size != bytes.len() - HEADER_SIZE {
            return Err(PackageError::InvalidHeader);
        }
        let mut header = [0u8; HEADER_SIZE];
        header.copy_from_slice(&bytes[..HEADER_SIZE]);
        let expected_header_crc = read_u32(bytes, 44)?;
        header[44..48].fill(0);
        if crc32c(&header) != expected_header_crc
            || crc32c(&bytes[HEADER_SIZE..]) != read_u32(bytes, 40)?
        {
            return Err(PackageError::InvalidChecksum);
        }
        let package = Self {
            bytes,
            payload: &bytes[HEADER_SIZE..],
            package_id: read_u64(bytes, 24)?,
            entry_count,
        };
        package.validate_entries()?;
        Ok(package)
    }

    pub const fn package_id(&self) -> u64 {
        self.package_id
    }

    pub const fn entry_count(&self) -> u32 {
        self.entry_count
    }

    pub const fn encoded_size(&self) -> usize {
        self.bytes.len()
    }

    pub fn visit(
        &self,
        mut visitor: impl FnMut(PackageEntry<'a>) -> Result<(), PackageError>,
    ) -> Result<(), PackageError> {
        let mut cursor = 0usize;
        for _ in 0..self.entry_count {
            let (entry, next) = decode_entry(self.payload, cursor)?;
            visitor(entry)?;
            cursor = next;
        }
        if cursor != self.payload.len() {
            return Err(PackageError::InvalidEntry);
        }
        Ok(())
    }

    fn validate_entries(&self) -> Result<(), PackageError> {
        let mut decoded = 0u32;
        let mut cursor = 0usize;
        while decoded < self.entry_count {
            let (entry, next) = decode_entry(self.payload, cursor)?;
            validate_path(entry.path)?;
            let mut prior_cursor = 0usize;
            for _ in 0..decoded {
                let (prior, prior_next) = decode_entry(self.payload, prior_cursor)?;
                if prior.path == entry.path {
                    return Err(PackageError::DuplicatePath);
                }
                prior_cursor = prior_next;
            }
            cursor = next;
            decoded += 1;
        }
        if cursor != self.payload.len() {
            return Err(PackageError::InvalidEntry);
        }
        Ok(())
    }
}

fn decode_entry<'a>(
    payload: &'a [u8],
    cursor: usize,
) -> Result<(PackageEntry<'a>, usize), PackageError> {
    let header = payload
        .get(cursor..cursor + ENTRY_HEADER_SIZE)
        .ok_or(PackageError::InvalidEntry)?;
    let path_length = u16::from_le_bytes(header[0..2].try_into().unwrap()) as usize;
    let kind = header[2];
    let flags = header[3];
    let mode = u32::from_le_bytes(header[4..8].try_into().unwrap());
    let data_length = usize::try_from(u64::from_le_bytes(header[8..16].try_into().unwrap()))
        .map_err(|_| PackageError::TooLarge)?;
    let data_crc = u32::from_le_bytes(header[16..20].try_into().unwrap());
    if path_length == 0
        || !matches!(kind, ENTRY_DIRECTORY | ENTRY_FILE)
        || flags & !(FLAG_EXECUTABLE | FLAG_SYSTEM_OWNED) != 0
        || header[20..32].iter().any(|byte| *byte != 0)
        || (kind == ENTRY_DIRECTORY && (data_length != 0 || flags & FLAG_EXECUTABLE != 0))
    {
        return Err(PackageError::InvalidEntry);
    }
    let path_start = cursor + ENTRY_HEADER_SIZE;
    let path_end = path_start
        .checked_add(path_length)
        .ok_or(PackageError::InvalidEntry)?;
    let data_end = path_end
        .checked_add(data_length)
        .ok_or(PackageError::InvalidEntry)?;
    let path = core::str::from_utf8(
        payload
            .get(path_start..path_end)
            .ok_or(PackageError::InvalidEntry)?,
    )
    .map_err(|_| PackageError::InvalidPath)?;
    let data = payload
        .get(path_end..data_end)
        .ok_or(PackageError::InvalidEntry)?;
    if crc32c(data) != data_crc {
        return Err(PackageError::InvalidChecksum);
    }
    let next = data_end
        .checked_add(7)
        .ok_or(PackageError::InvalidEntry)?
        & !7;
    if next > payload.len() || payload[data_end..next].iter().any(|byte| *byte != 0) {
        return Err(PackageError::InvalidEntry);
    }
    Ok((
        PackageEntry {
            path,
            kind,
            flags,
            mode,
            data,
        },
        next,
    ))
}

fn validate_path(path: &str) -> Result<(), PackageError> {
    if !path.starts_with('/')
        || path == "/"
        || path.ends_with('/')
        || path.len() > 1024
        || path.bytes().any(|byte| byte == 0)
        || path
            .split('/')
            .skip(1)
            .any(|part| part.is_empty() || part == "." || part == "..")
    {
        return Err(PackageError::InvalidPath);
    }
    Ok(())
}

fn read_u32(bytes: &[u8], offset: usize) -> Result<u32, PackageError> {
    Ok(u32::from_le_bytes(
        bytes
            .get(offset..offset + 4)
            .ok_or(PackageError::InvalidHeader)?
            .try_into()
            .unwrap(),
    ))
}

fn read_u64(bytes: &[u8], offset: usize) -> Result<u64, PackageError> {
    Ok(u64::from_le_bytes(
        bytes
            .get(offset..offset + 8)
            .ok_or(PackageError::InvalidHeader)?
            .try_into()
            .unwrap(),
    ))
}


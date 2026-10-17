//! CRC32C integrity checks used for superblocks, journal records, and data.
//!
//! Every block the filesystem writes or reads, every journal record and the
//! whole system package at boot pass through here, so speed matters. CPUs with
//! SSE4.2 use the `crc32` instruction (8 bytes per step); others use a
//! slicing-by-8 table built at compile time. Both compute the same Castagnoli
//! CRC as the bit-at-a-time definition (`crc32c_reference`).

use core::sync::atomic::{AtomicU8, Ordering};

const POLY: u32 = 0x82f6_3b78;

const fn make_tables() -> [[u32; 256]; 8] {
    let mut tables = [[0u32; 256]; 8];
    let mut i = 0;
    while i < 256 {
        let mut crc = i as u32;
        let mut bit = 0;
        while bit < 8 {
            crc = (crc >> 1) ^ (POLY & 0u32.wrapping_sub(crc & 1));
            bit += 1;
        }
        tables[0][i] = crc;
        i += 1;
    }
    let mut t = 1;
    while t < 8 {
        let mut i = 0;
        while i < 256 {
            let previous = tables[t - 1][i];
            tables[t][i] = (previous >> 8) ^ tables[0][(previous & 0xff) as usize];
            i += 1;
        }
        t += 1;
    }
    tables
}

static TABLES: [[u32; 256]; 8] = make_tables();

/// 0 = not probed yet, 1 = software tables, 2 = SSE4.2 instruction.
static BACKEND: AtomicU8 = AtomicU8::new(0);

fn backend() -> u8 {
    let current = BACKEND.load(Ordering::Relaxed);
    if current != 0 {
        return current;
    }
    // CPUID leaf 1, ECX bit 20: SSE4.2 (which provides crc32).
    let ecx = unsafe { core::arch::x86_64::__cpuid(1).ecx };
    let chosen = if ecx & (1 << 20) != 0 { 2 } else { 1 };
    BACKEND.store(chosen, Ordering::Relaxed);
    chosen
}

pub fn crc32c(bytes: &[u8]) -> u32 {
    if backend() == 2 {
        unsafe { crc32c_sse42(bytes) }
    } else {
        crc32c_tables(bytes)
    }
}

fn crc32c_tables(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    let mut chunks = bytes.chunks_exact(8);
    for chunk in &mut chunks {
        let low = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]) ^ crc;
        let high = u32::from_le_bytes([chunk[4], chunk[5], chunk[6], chunk[7]]);
        crc = TABLES[7][(low & 0xff) as usize]
            ^ TABLES[6][((low >> 8) & 0xff) as usize]
            ^ TABLES[5][((low >> 16) & 0xff) as usize]
            ^ TABLES[4][(low >> 24) as usize]
            ^ TABLES[3][(high & 0xff) as usize]
            ^ TABLES[2][((high >> 8) & 0xff) as usize]
            ^ TABLES[1][((high >> 16) & 0xff) as usize]
            ^ TABLES[0][(high >> 24) as usize];
    }
    for &byte in chunks.remainder() {
        crc = (crc >> 8) ^ TABLES[0][((crc ^ byte as u32) & 0xff) as usize];
    }
    !crc
}

#[target_feature(enable = "sse4.2")]
unsafe fn crc32c_sse42(bytes: &[u8]) -> u32 {
    use core::arch::x86_64::{_mm_crc32_u64, _mm_crc32_u8};
    let mut crc = !0u64;
    let mut chunks = bytes.chunks_exact(8);
    for chunk in &mut chunks {
        let word = u64::from_le_bytes([
            chunk[0], chunk[1], chunk[2], chunk[3], chunk[4], chunk[5], chunk[6], chunk[7],
        ]);
        crc = _mm_crc32_u64(crc, word);
    }
    let mut crc = crc as u32;
    for &byte in chunks.remainder() {
        crc = _mm_crc32_u8(crc, byte);
    }
    !crc
}

/// The bit-at-a-time definition, kept as the reference the fast paths are
/// tested against.
pub fn crc32c_reference(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &byte in bytes {
        crc ^= byte as u32;
        for _ in 0..8 {
            let mask = 0u32.wrapping_sub(crc & 1);
            crc = (crc >> 1) ^ (POLY & mask);
        }
    }
    !crc
}

/// Known-answer and cross-backend checks (boot tests).
pub fn self_test() -> Result<(), &'static str> {
    // RFC 3720 B.4 check value for "123456789".
    if crc32c_tables(b"123456789") != 0xe306_9283 || crc32c_reference(b"123456789") != 0xe306_9283 {
        return Err("crc32c: known answer");
    }
    let mut sample = [0u8; 1031];
    let mut state = 0x1234_5678u32;
    for byte in sample.iter_mut() {
        state = state.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
        *byte = (state >> 24) as u8;
    }
    for length in [0usize, 1, 7, 8, 9, 63, 512, 1031] {
        let slice = &sample[..length];
        let reference = crc32c_reference(slice);
        if crc32c_tables(slice) != reference || crc32c(slice) != reference {
            return Err("crc32c: backends disagree");
        }
    }
    Ok(())
}

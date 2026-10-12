//! CRC32C integrity checks used for superblocks, journal records, and data.

/// Castagnoli CRC32C. The table-free implementation keeps the early kernel
/// image small; a hardware-accelerated backend can replace it transparently.
pub fn crc32c(bytes: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &byte in bytes {
        crc ^= byte as u32;
        for _ in 0..8 {
            let mask = 0u32.wrapping_sub(crc & 1);
            crc = (crc >> 1) ^ (0x82f6_3b78 & mask);
        }
    }
    !crc
}

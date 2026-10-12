//! Emuru storage stack.
//!
//! Hardware transports terminate at `BlockDeviceObject`; the object filesystem
//! never receives DMA addresses, MMIO mappings, USB packets, or driver memory.

pub mod block;
pub mod checksum;
pub mod crypto;
pub mod extent;
pub mod fs;
pub mod nvme;
pub mod package;
pub mod partition;
pub mod runtime;
mod tests;

pub use tests::run as run_self_tests;

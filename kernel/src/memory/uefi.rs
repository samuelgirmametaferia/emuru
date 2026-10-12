use super::address::PhysAddr;

#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EfiMemoryType {
    ReservedMemoryType = 0,
    LoaderCode = 1,
    LoaderData = 2,
    BootServicesCode = 3,
    BootServicesData = 4,
    RuntimeServicesCode = 5,
    RuntimeServicesData = 6,
    ConventionalMemory = 7,
    UnusableMemory = 8,
    ACPIReclaimMemory = 9,
    ACPIMemoryNVS = 10,
    MemoryMappedIO = 11,
    MemoryMappedIOPortSpace = 12,
    PalCode = 13,
    PersistentMemory = 14,
}

/// Raw UEFI Memory Descriptor layout matching the C bootloader structure
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct EfiMemoryDescriptor {
    pub memory_type: u32,
    pub pad: u32,
    pub phys_start: u64,
    pub virt_start: u64,
    pub number_of_pages: u64,
    pub attribute: u64,
}

impl EfiMemoryDescriptor {
    /// Returns true if the memory region is general-purpose usable RAM
    #[inline]
    pub fn is_usable(&self) -> bool {
        // Only trust memory the firmware has *always* considered free RAM.
        // BootServicesCode/BootServicesData are only safely reclaimable
        // after ExitBootServices, and even then only once you're no longer
        // relying on any structure (like your current stack) that may live
        // inside them. Do not hand these to the PMM during early boot.
        self.memory_type == EfiMemoryType::ConventionalMemory as u32
    }

    /// Total size of this memory block in bytes (1 UEFI page = 4096 bytes)
    #[inline]
    pub fn byte_size(&self) -> u64 {
        self.number_of_pages * 4096
    }

    /// Starting physical address wrapped in our type-safe PhysAddr struct
    #[inline]
    pub fn phys_start(&self) -> PhysAddr {
        PhysAddr::new(self.phys_start)
    }

    /// Ending physical address (exclusive)
    #[inline]
    pub fn phys_end(&self) -> PhysAddr {
        PhysAddr::new(self.phys_start + self.byte_size())
    }
}

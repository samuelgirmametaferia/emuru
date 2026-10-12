// src/memory/vmm.rs

use super::address::{PhysAddr, VirtAddr};
use super::pmm;
use super::uefi::{EfiMemoryDescriptor, EfiMemoryType};
use crate::serial_log;
use crate::sync::IrqSafeSpinlock;
use core::sync::atomic::{AtomicU64, Ordering};

/// Standard page size (4 KiB)
pub const PAGE_SIZE: u64 = 4096;
/// 2 MiB Huge Page size
pub const HUGE_PAGE_2MB: u64 = 2 * 1024 * 1024;
/// 1 GiB Huge Page size
pub const HUGE_PAGE_1GB: u64 = 1024 * 1024 * 1024;

/// Physical address mask for x86_64 page table entries (bits 12 to 51)
const PTE_ADDR_MASK: u64 = 0x000FFFFFFFFFF000;

/// Emuru's declared physical-memory target. Reaching the full target requires
/// five-level paging because a four-level higher half is only 128 TiB wide.
pub const TARGET_PHYSICAL_MEMORY: u64 = 256 * 1024 * 1024 * 1024 * 1024;

/// Serializes mutations of the active page-table hierarchy across CPUs.
static PAGE_TABLE_LOCK: IrqSafeSpinlock<()> = IrqSafeSpinlock::new(());
const MMIO_WINDOW_START: u64 = 0xffff_fe00_0000_0000;
const MMIO_WINDOW_END: u64 = 0xffff_ff00_0000_0000;
static NEXT_MMIO_VIRTUAL: AtomicU64 = AtomicU64::new(MMIO_WINDOW_START);

/// Page Table Entry (PTE) Flags
pub mod flags {
    pub const PRESENT: u64 = 1 << 0;
    pub const WRITABLE: u64 = 1 << 1;
    pub const USER_ACCESSIBLE: u64 = 1 << 2;
    pub const WRITE_THROUGH: u64 = 1 << 3;
    pub const CACHE_DISABLE: u64 = 1 << 4;
    pub const ACCESSED: u64 = 1 << 5;
    pub const DIRTY: u64 = 1 << 6;
    pub const HUGE_PAGE: u64 = 1 << 7;
    pub const GLOBAL: u64 = 1 << 8;
    pub const NO_EXECUTE: u64 = 1 << 63;
}

/// Represents a 512-entry x86_64 Page Table at any level (PML4, PDPT, PD, PT)
#[repr(C, align(4096))]
pub struct PageTable {
    entries: [u64; 512],
}

impl PageTable {
    /// Zeroes out all entries in the page table
    pub fn clear(&mut self) {
        for entry in self.entries.iter_mut() {
            *entry = 0;
        }
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.entries.iter().all(|&entry| entry == 0)
    }
}

/// Decomposes a virtual address into its respective page table indices and page offset
pub struct PageIndices {
    pub pml4: usize,
    pub pdpt: usize,
    pub pd: usize,
    pub pt: usize,
    pub offset: usize,
}

impl PageIndices {
    pub fn from_addr(addr: VirtAddr) -> Self {
        let v = addr.as_u64();
        Self {
            pml4: ((v >> 39) & 0x1FF) as usize,
            pdpt: ((v >> 30) & 0x1FF) as usize,
            pd: ((v >> 21) & 0x1FF) as usize,
            pt: ((v >> 12) & 0x1FF) as usize,
            offset: (v & 0xFFF) as usize,
        }
    }
}

/// Production Virtual Memory Manager context supporting full 4-level mapping,
/// huge pages (2MB/1GB), translation lookups, and safe unmapping.
pub struct VmmManager {
    pml4_phys: PhysAddr,
    hhdm_offset: u64,
    use_identity: bool,
}
impl VmmManager {
    /// Creates a new VMM manager wrapping an active PML4 physical frame and HHDM base
    pub const unsafe fn new(pml4_phys: PhysAddr, hhdm_offset: u64) -> Self {
        Self {
            pml4_phys,
            hhdm_offset,
            use_identity: false,
        }
    }

    #[inline]
    fn phys_to_virt(&self, p: PhysAddr) -> *mut PageTable {
        if self.use_identity {
            p.as_u64() as *mut PageTable // identity: virt == phys, UEFI map still active
        } else {
            VirtAddr::new(p.as_u64() + self.hhdm_offset).as_mut_ptr()
        }
    }

    /// Loads this VMM context's PML4 root into the CPU CR3 register
    pub unsafe fn switch_to(&self) {
        core::arch::asm!(
            "mov cr3, {}",
            in(reg) self.pml4_phys.as_u64(),
            options(nostack, preserves_flags)
        );
    }

    /// Maps a standard 4 KiB virtual page to a physical frame with specified flags
    pub unsafe fn map_page(
        &mut self,
        virt: VirtAddr,
        phys: PhysAddr,
        flags: u64,
    ) -> Result<(), &'static str> {
        let _page_table_guard = PAGE_TABLE_LOCK.lock();
        let indices = PageIndices::from_addr(virt);
        let pml4_ptr = self.phys_to_virt(self.pml4_phys);
        let pml4 = &mut *pml4_ptr;

        // 1. PML4 -> PDPT
        let pdpt_phys = if (pml4.entries[indices.pml4] & flags::PRESENT) == 0 {
            let new_frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PDPT frame")?;
            let new_table = self.phys_to_virt(new_frame);
            (*new_table).clear();

            pml4.entries[indices.pml4] =
                new_frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            new_frame
        } else {
            PhysAddr::new(pml4.entries[indices.pml4] & PTE_ADDR_MASK)
        };

        let pdpt_ptr = self.phys_to_virt(pdpt_phys);
        let pdpt = &mut *pdpt_ptr;

        // 2. PDPT -> PD
        let pd_phys = if (pdpt.entries[indices.pdpt] & flags::PRESENT) == 0 {
            let new_frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PD frame")?;
            let new_table = self.phys_to_virt(new_frame);
            (*new_table).clear();

            pdpt.entries[indices.pdpt] =
                new_frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            new_frame
        } else {
            if (pdpt.entries[indices.pdpt] & flags::HUGE_PAGE) != 0 {
                let huge_base = pdpt.entries[indices.pdpt] & PTE_ADDR_MASK;
                let mapped_phys = huge_base + (virt.as_u64() & (HUGE_PAGE_1GB - 1));
                if mapped_phys == phys.as_u64() {
                    return Ok(());
                }
                return Err("VMM: Cannot map 4KiB page over an existing 1GiB huge page mapping");
            }
            PhysAddr::new(pdpt.entries[indices.pdpt] & PTE_ADDR_MASK)
        };

        let pd_ptr = self.phys_to_virt(pd_phys);
        let pd = &mut *pd_ptr;

        // 3. PD -> PT
        let pt_phys = if (pd.entries[indices.pd] & flags::PRESENT) == 0 {
            let new_frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PT frame")?;
            let new_table = self.phys_to_virt(new_frame);
            (*new_table).clear();

            pd.entries[indices.pd] =
                new_frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            new_frame
        } else {
            // A direct-map huge page may already cover this exact physical page.
            // In that case the requested mapping already exists and must not be
            // treated as an allocation failure.
            if (pd.entries[indices.pd] & flags::HUGE_PAGE) != 0 {
                let huge_base = pd.entries[indices.pd] & PTE_ADDR_MASK;
                let mapped_phys = huge_base + (virt.as_u64() & (HUGE_PAGE_2MB - 1));
                if mapped_phys == phys.as_u64() {
                    return Ok(());
                }
                return Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping");
            }
            PhysAddr::new(pd.entries[indices.pd] & PTE_ADDR_MASK)
        };

        let pt_ptr = self.phys_to_virt(pt_phys);
        let pt = &mut *pt_ptr;

        // 4. Set Page Table Entry
        pt.entries[indices.pt] = phys.as_u64() | flags | flags::PRESENT;

        // Invalidate TLB entry for this address
        core::arch::asm!("invlpg [{0}]", in(reg) virt.as_u64(), options(nostack, preserves_flags));

        Ok(())
    }

    /// Maps a 1 GiB page at the Page Directory Pointer Table level. This is
    /// essential for multi-terabyte direct maps: 256 TiB needs 262,144 such
    /// entries instead of more than 134 million 2 MiB entries.
    pub unsafe fn map_huge_page_1gb(
        &mut self,
        virt: VirtAddr,
        phys: PhysAddr,
        flags: u64,
    ) -> Result<(), &'static str> {
        let _page_table_guard = PAGE_TABLE_LOCK.lock();
        if !virt.is_aligned(HUGE_PAGE_1GB) || !phys.is_aligned(HUGE_PAGE_1GB) {
            return Err("VMM: 1GiB huge page addresses must be 1GiB aligned");
        }

        let indices = PageIndices::from_addr(virt);
        let pml4 = &mut *self.phys_to_virt(self.pml4_phys);
        let pdpt_phys = if (pml4.entries[indices.pml4] & flags::PRESENT) == 0 {
            let frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PDPT frame")?;
            (*self.phys_to_virt(frame)).clear();
            pml4.entries[indices.pml4] =
                frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            frame
        } else {
            PhysAddr::new(pml4.entries[indices.pml4] & PTE_ADDR_MASK)
        };

        let pdpt = &mut *self.phys_to_virt(pdpt_phys);
        if (pdpt.entries[indices.pdpt] & flags::PRESENT) != 0 {
            return Err("VMM: 1GiB page collides with an existing mapping");
        }
        pdpt.entries[indices.pdpt] = phys.as_u64() | flags | flags::HUGE_PAGE | flags::PRESENT;
        core::arch::asm!("invlpg [{0}]", in(reg) virt.as_u64(), options(nostack, preserves_flags));
        Ok(())
    }

    /// Maps a 2 MiB huge page directly at the Page Directory level
    pub unsafe fn map_huge_page_2mb(
        &mut self,
        virt: VirtAddr,
        phys: PhysAddr,
        flags: u64,
    ) -> Result<(), &'static str> {
        let _page_table_guard = PAGE_TABLE_LOCK.lock();
        if !virt.is_aligned(HUGE_PAGE_2MB) || !phys.is_aligned(HUGE_PAGE_2MB) {
            return Err("VMM: 2MiB huge page addresses must be 2MiB aligned");
        }

        let indices = PageIndices::from_addr(virt);
        let pml4_ptr = self.phys_to_virt(self.pml4_phys);
        let pml4 = &mut *pml4_ptr;

        // 1. PML4 -> PDPT
        let pdpt_phys = if (pml4.entries[indices.pml4] & flags::PRESENT) == 0 {
            let new_frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PDPT frame")?;
            let new_table = self.phys_to_virt(new_frame);
            (*new_table).clear();

            pml4.entries[indices.pml4] =
                new_frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            new_frame
        } else {
            PhysAddr::new(pml4.entries[indices.pml4] & PTE_ADDR_MASK)
        };

        let pdpt_ptr = self.phys_to_virt(pdpt_phys);
        let pdpt = &mut *pdpt_ptr;

        // 2. PDPT -> PD
        let pd_phys = if (pdpt.entries[indices.pdpt] & flags::PRESENT) == 0 {
            let new_frame = pmm::allocate_frame(0).ok_or("VMM: Failed to allocate PD frame")?;
            let new_table = self.phys_to_virt(new_frame);
            (*new_table).clear();

            pdpt.entries[indices.pdpt] =
                new_frame.as_u64() | flags::PRESENT | flags::WRITABLE | flags::USER_ACCESSIBLE;
            new_frame
        } else {
            PhysAddr::new(pdpt.entries[indices.pdpt] & PTE_ADDR_MASK)
        };

        let pd_ptr = self.phys_to_virt(pd_phys);
        let pd = &mut *pd_ptr;

        // 3. Set 2 MiB Huge Page Entry at PD level
        pd.entries[indices.pd] = phys.as_u64() | flags | flags::HUGE_PAGE | flags::PRESENT;
        core::arch::asm!("invlpg [{0}]", in(reg) virt.as_u64(), options(nostack, preserves_flags));

        Ok(())
    }

    /// Resolves a virtual address to its corresponding physical address
    pub unsafe fn translate(&self, virt: VirtAddr) -> Option<PhysAddr> {
        let _page_table_guard = PAGE_TABLE_LOCK.lock();
        let indices = PageIndices::from_addr(virt);
        let pml4_ptr = self.phys_to_virt(self.pml4_phys);
        let pml4 = &*pml4_ptr;

        if (pml4.entries[indices.pml4] & flags::PRESENT) == 0 {
            return None;
        }
        let pdpt_phys = PhysAddr::new(pml4.entries[indices.pml4] & PTE_ADDR_MASK);
        let pdpt = &*self.phys_to_virt(pdpt_phys);

        if (pdpt.entries[indices.pdpt] & flags::PRESENT) == 0 {
            return None;
        }
        if (pdpt.entries[indices.pdpt] & flags::HUGE_PAGE) != 0 {
            let base = pdpt.entries[indices.pdpt] & PTE_ADDR_MASK;
            return Some(PhysAddr::new(base + (virt.as_u64() & (HUGE_PAGE_1GB - 1))));
        }
        let pd_phys = PhysAddr::new(pdpt.entries[indices.pdpt] & PTE_ADDR_MASK);
        let pd = &*self.phys_to_virt(pd_phys);

        if (pd.entries[indices.pd] & flags::PRESENT) == 0 {
            return None;
        }

        // Check if it's a 2 MiB huge page
        if (pd.entries[indices.pd] & flags::HUGE_PAGE) != 0 {
            let base_phys = PhysAddr::new(pd.entries[indices.pd] & PTE_ADDR_MASK);
            return Some(base_phys + (virt.as_u64() & (HUGE_PAGE_2MB - 1)));
        }

        let pt_phys = PhysAddr::new(pd.entries[indices.pd] & PTE_ADDR_MASK);
        let pt = &*self.phys_to_virt(pt_phys);

        if (pt.entries[indices.pt] & flags::PRESENT) == 0 {
            return None;
        }

        let base_phys = PhysAddr::new(pt.entries[indices.pt] & PTE_ADDR_MASK);
        Some(base_phys + indices.offset as u64)
    }

    /// Unmaps a standard 4 KiB virtual page
    pub unsafe fn unmap_page(&mut self, virt: VirtAddr) -> Result<(), &'static str> {
        let _page_table_guard = PAGE_TABLE_LOCK.lock();
        let indices = PageIndices::from_addr(virt);
        let pml4_ptr = self.phys_to_virt(self.pml4_phys);
        let pml4 = &*pml4_ptr;

        if (pml4.entries[indices.pml4] & flags::PRESENT) == 0 {
            return Err("VMM: Virtual address not mapped (PML4 missing)");
        }
        let pdpt_phys = PhysAddr::new(pml4.entries[indices.pml4] & PTE_ADDR_MASK);
        let pdpt = &*self.phys_to_virt(pdpt_phys);

        if (pdpt.entries[indices.pdpt] & flags::PRESENT) == 0 {
            return Err("VMM: Virtual address not mapped (PDPT missing)");
        }
        if (pdpt.entries[indices.pdpt] & flags::HUGE_PAGE) != 0 {
            return Err("VMM: Cannot unmap 4KiB page from a 1GiB huge page slot using unmap_page");
        }
        let pd_phys = PhysAddr::new(pdpt.entries[indices.pdpt] & PTE_ADDR_MASK);
        let pd = &*self.phys_to_virt(pd_phys);

        if (pd.entries[indices.pd] & flags::PRESENT) == 0 {
            return Err("VMM: Virtual address not mapped (PD missing)");
        }

        if (pd.entries[indices.pd] & flags::HUGE_PAGE) != 0 {
            return Err("VMM: Cannot unmap 4KiB page from a 2MiB huge page slot using unmap_page");
        }

        let pt_phys = PhysAddr::new(pd.entries[indices.pd] & PTE_ADDR_MASK);
        let pt_ptr = self.phys_to_virt(pt_phys);
        let pt = &mut *pt_ptr;

        if (pt.entries[indices.pt] & flags::PRESENT) == 0 {
            return Err("VMM: Virtual address not mapped (PT entry missing)");
        }

        pt.entries[indices.pt] = 0;

        core::arch::asm!("invlpg [{0}]", in(reg) virt.as_u64(), options(nostack, preserves_flags));

        Ok(())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PagePermission {
    ReadOnly,
    ReadWrite,
    ReadExecute,
}

static mut HHDM_OFFSET: u64 = 0;
/*
pub unsafe fn init(hhdm_offset: u64, descriptors: &[EfiMemoryDescriptor],fb_base: u64,fb_size: u64) {
    HHDM_OFFSET = hhdm_offset;

    // Enable NXE (No-Execute Enable) in EFER MSR
    let mut low: u32;
    let mut high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0xC0000080u32, out("eax") low, out("edx") high);
core::arch::asm!(
    "wrmsr",
    in("ecx") 0xC0000080u32,
    in("eax") low | (1u32 << 11),
    in("edx") high
);
// Read back and verify
let mut verify_low: u32;
let mut verify_high: u32;
core::arch::asm!("rdmsr", in("ecx") 0xC0000080u32, out("eax") verify_low, out("edx") verify_high);
if (verify_low & (1 << 11)) == 0 {
    panic!("NXE failed to set in EFER");
}
    // Allocate and zero a new PML4
    // APs load this CR3 while still in the 32-bit transition stage, so the
    // root itself must be addressable below 4 GiB. Descendant tables and all
    // ordinary allocations remain free to use the full physical address space.
    let pml4_phys = pmm::allocate_frame_below(0, 0x1_0000_0000)
        .expect("VMM: failed to allocate a low-memory PML4");
    let pml4_ptr = (pml4_phys.as_u64() + hhdm_offset) as *mut PageTable;


    // We can't use phys_to_virt yet (no VmmManager), but UEFI identity map
    // still covers low physical memory so this direct cast is safe here.
    // However, UEFI identity maps physical == virtual for low memory, so use
    // the physical address directly to zero the PML4 before CR3 switch.
    let pml4_ptr_identity = pml4_phys.as_u64() as *mut PageTable;
    (*pml4_ptr_identity).clear();


    let mut vmm = VmmManager{pml4_phys, hhdm_offset, use_identity: true};

    // 1. Map all UEFI memory descriptors into the HHDM using 2MB huge pages
    //    where possible, falling back to 4KB pages for partial regions.
    for desc in descriptors {

        let phys_start = desc.phys_start().align_up(PAGE_SIZE);
        let phys_end = desc.phys_end().align_down(PAGE_SIZE);

        // Skip regions above 4GB — no backing RAM in current config
        if phys_start.as_u64() >= 0x100000000 {
            continue;
        }
        let phys_end = if phys_end.as_u64() > 0x100000000 {
            PhysAddr::new(0x100000000)
        } else {
            phys_end
        };

        if phys_start >= phys_end {
            continue;
        }

        let virt_start = VirtAddr::new(phys_start.as_u64() + hhdm_offset);
        let size = phys_end.as_u64() - phys_start.as_u64();

        // Use WRITABLE | NO_EXECUTE for data, CACHE_DISABLE for MMIO types
        let map_flags = match desc.memory_type {
            t if t == EfiMemoryType::MemoryMappedIO as u32
                || t == EfiMemoryType::MemoryMappedIOPortSpace as u32 =>
            {
                flags::WRITABLE | flags::CACHE_DISABLE | flags::NO_EXECUTE
            }
            _ => flags::WRITABLE | flags::NO_EXECUTE,
        };
        // Try 2MB huge pages for aligned, large regions
        let mut virt = virt_start;
        let mut phys = phys_start;
        let end_phys = phys_end;

        while phys < end_phys {
            let remaining = end_phys.as_u64() - phys.as_u64();


            if remaining >= HUGE_PAGE_2MB
                && phys.is_aligned(HUGE_PAGE_2MB)
                && virt.is_aligned(HUGE_PAGE_2MB)
            {


            let result = vmm.map_huge_page_2mb(virt, phys, map_flags);
            match result {
                    Ok(()) => {}
                    Err("VMM: 2MiB huge page addresses must be 2MiB aligned") => {
        // Misaligned, fall through to 4KB mapping instead
        vmm.map_page(virt, phys, map_flags).ok();
        virt += PAGE_SIZE;
        phys += PAGE_SIZE;
        continue;
    }
    Err(e) => panic!("VMM: failed to map 2MB HHDM page: {:?}", e),
}
virt += HUGE_PAGE_2MB;
phys += HUGE_PAGE_2MB;
            } else {

                let result = vmm.map_page(virt, phys, map_flags);
                match result {
                    Ok(()) => {}
                    Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping") => {
                        // Already covered by a huge page, skip this 4KB page
                    }
                    Err(e) => panic!("VMM: failed to map 4KB HHDM page: {:?}", e),
                }
                virt += PAGE_SIZE;
                phys += PAGE_SIZE;
            }
        }
    }

    // 2. Explicitly map the LAPIC MMIO region (0xFEE00000, 4KB)
    //    This is not in the UEFI memory map but must be accessible.
    let lapic_phys = PhysAddr::new(0xFEE00000);
    let lapic_virt = VirtAddr::new(0xFEE00000 + hhdm_offset);

    // The 2MB region containing 0xFEE00000 may already be huge-page mapped.
    // In QEMU this is fine; on real hardware you'd want to split the huge page
    // and remap the LAPIC page with CACHE_DISABLE.
    let _ = vmm.map_page(
        lapic_virt,
        lapic_phys,
        flags::WRITABLE | flags::CACHE_DISABLE | flags::NO_EXECUTE,
    );


    let fb_phys_start = PhysAddr::new(fb_base).align_down(PAGE_SIZE);
    let fb_phys_end = PhysAddr::new(fb_base + fb_size).align_up(PAGE_SIZE);
    let mut fb_phys = fb_phys_start;
    while fb_phys < fb_phys_end {
        // Identity map (so pre-CR3-switch code / early panic paths still work)
        let identity_virt = VirtAddr::new(fb_phys.as_u64());
        let _ = vmm.map_page(
            identity_virt,
            fb_phys,
            flags::WRITABLE | flags::NO_EXECUTE,
        );
        // HHDM map (so later kernel code using hhdm_offset works)
        let hhdm_virt = VirtAddr::new(fb_phys.as_u64() + hhdm_offset);
        let _ = vmm.map_page(
            hhdm_virt,
            fb_phys,
            flags::WRITABLE | flags::NO_EXECUTE,
        );
        fb_phys += PAGE_SIZE;
    }


    // 3. Identity-map the kernel's own physical region so instruction fetch
    //    continues to work after the CR3 switch (before higher-half jump).
    //    Read the current CR3 to find where the kernel is loaded.

    let mut current_cr3: u64;
    core::arch::asm!("mov {}, cr3", out(reg) current_cr3, options(nostack, preserves_flags));


    // Walk descriptors to find LoaderCode/LoaderData and identity-map them
// Step 3: Identity-map ALL physical memory so execution continues
// seamlessly after CR3 switch. virt == phys for all mapped regions.
for desc in descriptors {
    let phys_start = desc.phys_start().align_up(PAGE_SIZE);
    let phys_end = desc.phys_end().align_down(PAGE_SIZE);

    if phys_start.as_u64() >= 0x100000000 {
        continue;
    }
    let phys_end = if phys_end.as_u64() > 0x100000000 {
        PhysAddr::new(0x100000000)
    } else {
        phys_end
    };

    if phys_start >= phys_end {
        continue;
    }

    let mut phys = phys_start;
while phys < phys_end {
    let virt = VirtAddr::new(phys.as_u64());
    match vmm.map_page(virt, phys, flags::WRITABLE | flags::NO_EXECUTE) {
        Ok(()) => {}
        Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping") => {}
        Err(e) => panic!("Identity map failed at phys {:#X}: {}", phys.as_u64(), e),
    }
    phys += PAGE_SIZE;
}


}



    // 4. Switch CR3 to the new page tables
    vmm.switch_to();

    vmm.use_identity = false; // now phys_to_virt uses HHDM
    // Store the active VMM globally if you have a global VMM slot,
    // otherwise the mappings are live in CR3 and LAPIC is now accessible.

}*/
pub unsafe fn init(
    hhdm_offset: u64,
    descriptors: &[EfiMemoryDescriptor],
    fb_base: u64,
    fb_size: u64,
) {
    HHDM_OFFSET = hhdm_offset;

    let highest_physical = descriptors
        .iter()
        .map(|descriptor| descriptor.phys_end().as_u64())
        .max()
        .unwrap_or(0);
    assert!(
        highest_physical <= TARGET_PHYSICAL_MEMORY,
        "VMM: firmware reports physical addresses beyond Emuru's 256 TiB target"
    );

    // With the current four-level page tables the flat HHDM can occupy only
    // the bytes between its base and the top of the canonical address space.
    // Refuse to wrap into a non-canonical/lower-half address; LA57 will widen
    // this contract for the full 256 TiB target.
    let direct_map_capacity = 0u64.wrapping_sub(hhdm_offset);
    assert!(
        highest_physical <= direct_map_capacity,
        "VMM: installed RAM exceeds the four-level HHDM; LA57 is required"
    );

    // Enable NXE (No-Execute Enable) in EFER MSR
    let mut low: u32;
    let mut high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0xC0000080u32, out("eax") low, out("edx") high);
    core::arch::asm!(
        "wrmsr",
        in("ecx") 0xC0000080u32,
        in("eax") low | (1u32 << 11),
        in("edx") high
    );

    // Read back and verify
    let mut verify_low: u32;
    let mut verify_high: u32;
    core::arch::asm!("rdmsr", in("ecx") 0xC0000080u32, out("eax") verify_low, out("edx") verify_high);
    if (verify_low & (1 << 11)) == 0 {
        panic!("NXE failed to set in EFER");
    }

    // Allocate and zero a new PML4
    // APs load this CR3 while still in the 32-bit transition stage, so the
    // root itself must remain below 4 GiB. Descendant page tables and ordinary
    // allocations can still use the full physical address space.
    let pml4_phys = pmm::allocate_frame_below(0, 0x1_0000_0000)
        .expect("VMM: failed to allocate a low-memory PML4");

    // UEFI identity map covers low physical memory, so this direct cast is safe here.
    let pml4_ptr_identity = pml4_phys.as_u64() as *mut PageTable;
    (*pml4_ptr_identity).clear();

    let mut vmm = VmmManager {
        pml4_phys,
        hhdm_offset,
        use_identity: true,
    };
    let supports_1gb_pages = {
        let maximum = core::arch::x86_64::__cpuid(0x8000_0000).eax;
        maximum >= 0x8000_0001 && (core::arch::x86_64::__cpuid(0x8000_0001).edx & (1 << 26)) != 0
    };
    let mut direct_pages_1gb = 0u64;
    let mut direct_pages_2mb = 0u64;
    let mut direct_pages_4kb = 0u64;

    // 1. Map all UEFI memory descriptors into the HHDM
    for desc in descriptors {
        let phys_start = desc.phys_start().align_up(PAGE_SIZE);
        let phys_end = desc.phys_end().align_down(PAGE_SIZE);

        if phys_start >= phys_end {
            continue;
        }

        let virt_start = VirtAddr::new(phys_start.as_u64() + hhdm_offset);

        // SMART FILTER: Identify executable UEFI memory regions
        let is_code = desc.memory_type == 1 // EfiLoaderCode
                   || desc.memory_type == 3 // EfiBootServicesCode
                   || desc.memory_type == 5; // EfiRuntimeServicesCode

        let map_flags = match desc.memory_type {
            t if t == EfiMemoryType::MemoryMappedIO as u32
                || t == EfiMemoryType::MemoryMappedIOPortSpace as u32 =>
            {
                flags::WRITABLE | flags::CACHE_DISABLE | flags::NO_EXECUTE
            }
            _ if is_code => flags::WRITABLE, // Code gets execution rights
            _ => flags::WRITABLE | flags::NO_EXECUTE, // Data gets NX
        };

        let mut virt = virt_start;
        let mut phys = phys_start;
        let end_phys = phys_end;

        while phys < end_phys {
            let remaining = end_phys.as_u64() - phys.as_u64();

            if supports_1gb_pages
                && remaining >= HUGE_PAGE_1GB
                && phys.is_aligned(HUGE_PAGE_1GB)
                && virt.is_aligned(HUGE_PAGE_1GB)
            {
                vmm.map_huge_page_1gb(virt, phys, map_flags)
                    .unwrap_or_else(|e| panic!("VMM: failed to map 1GiB HHDM page: {:?}", e));
                direct_pages_1gb += 1;
                virt += HUGE_PAGE_1GB;
                phys += HUGE_PAGE_1GB;
            } else if remaining >= HUGE_PAGE_2MB
                && phys.is_aligned(HUGE_PAGE_2MB)
                && virt.is_aligned(HUGE_PAGE_2MB)
            {
                let result = vmm.map_huge_page_2mb(virt, phys, map_flags);
                match result {
                    Ok(()) => {}
                    Err("VMM: 2MiB huge page addresses must be 2MiB aligned") => {
                        vmm.map_page(virt, phys, map_flags).ok();
                        virt += PAGE_SIZE;
                        phys += PAGE_SIZE;
                        continue;
                    }
                    Err(e) => panic!("VMM: failed to map 2MB HHDM page: {:?}", e),
                }
                direct_pages_2mb += 1;
                virt += HUGE_PAGE_2MB;
                phys += HUGE_PAGE_2MB;
            } else {
                let result = vmm.map_page(virt, phys, map_flags);
                match result {
                    Ok(()) => {}
                    Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping") => {}
                    Err(e) => panic!("VMM: failed to map 4KB HHDM page: {:?}", e),
                }
                direct_pages_4kb += 1;
                virt += PAGE_SIZE;
                phys += PAGE_SIZE;
            }
        }
    }
    serial_log!(
        "VMM: HHDM pages 1GiB={} 2MiB={} 4KiB={} capacity={} TiB",
        direct_pages_1gb,
        direct_pages_2mb,
        direct_pages_4kb,
        direct_map_capacity / (1024 * 1024 * 1024 * 1024)
    );

    // 2. Explicitly map the LAPIC MMIO region (0xFEE00000, 4KB)
    let lapic_phys = PhysAddr::new(0xFEE00000);
    let lapic_virt = VirtAddr::new(0xFEE00000 + hhdm_offset);

    let _ = vmm.map_page(
        lapic_virt,
        lapic_phys,
        flags::WRITABLE | flags::CACHE_DISABLE | flags::NO_EXECUTE,
    );

    // Map Framebuffer
    let fb_phys_start = PhysAddr::new(fb_base).align_down(PAGE_SIZE);
    let fb_phys_end = PhysAddr::new(fb_base + fb_size).align_up(PAGE_SIZE);
    let mut fb_phys = fb_phys_start;
    while fb_phys < fb_phys_end {
        // Identity map for early panic paths
        let identity_virt = VirtAddr::new(fb_phys.as_u64());
        let _ = vmm.map_page(identity_virt, fb_phys, flags::WRITABLE | flags::NO_EXECUTE);
        // HHDM map for kernel operations
        let hhdm_virt = VirtAddr::new(fb_phys.as_u64() + hhdm_offset);
        let _ = vmm.map_page(hhdm_virt, fb_phys, flags::WRITABLE | flags::NO_EXECUTE);
        fb_phys += PAGE_SIZE;
    }

    // 3. Identity-map the AP trampoline region (0x8000-0x9000) for SMP boot
    // This region is not in the UEFI memory map but APs need to execute code here
    for phys in (0x8000u64..0x9000).step_by(4096) {
        let virt = VirtAddr::new(phys);
        match vmm.map_page(virt, PhysAddr::new(phys), flags::WRITABLE) {
            Ok(()) => {
                serial_log!("VMM: identity-mapped trampoline page at {:#x}", phys);
            }
            Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping") => {
                serial_log!(
                    "VMM: trampoline page {:#x} already covered by huge page",
                    phys
                );
            }
            Err(e) => panic!("Failed to identity-map trampoline at {:#x}: {}", phys, e),
        }
    }

    // 4. Keep firmware/kernel-owned regions identity mapped so the current
    // instruction stream, stack, boot information, and runtime data survive
    // the CR3 switch. Conventional RAM is available exclusively through the
    // HHDM; identity-mapping it page-by-page makes boot time and page-table
    // memory grow linearly with installed RAM.
    for desc in descriptors {
        if desc.is_usable() {
            continue;
        }
        let phys_start = desc.phys_start().align_up(PAGE_SIZE);
        let phys_end = desc.phys_end().align_down(PAGE_SIZE);

        if phys_start >= phys_end {
            continue;
        }

        // SMART FILTER: Apply the same code vs data logic to the identity map
        let is_code = desc.memory_type == 1 || desc.memory_type == 3 || desc.memory_type == 5;

        let identity_flags = if is_code {
            flags::WRITABLE // Ensure RIP can fetch the next instruction
        } else {
            flags::WRITABLE | flags::NO_EXECUTE
        };

        let mut phys = phys_start;
        while phys < phys_end {
            let virt = VirtAddr::new(phys.as_u64());
            match vmm.map_page(virt, phys, identity_flags) {
                Ok(()) => {}
                Err("VMM: Cannot map 4KiB page over an existing 2MiB huge page mapping") => {}
                Err(e) => panic!("Identity map failed at phys {:#X}: {}", phys.as_u64(), e),
            }
            phys += PAGE_SIZE;
        }
    }

    // Ensure the AP trampoline remains executable even if firmware described
    // an overlapping low-memory region as non-executable data.
    vmm.map_page(
        VirtAddr::new(0x8000),
        PhysAddr::new(0x8000),
        flags::WRITABLE,
    )
    .expect("VMM: failed to make AP trampoline executable");

    // 4. Switch CR3 to the new page tables
    vmm.switch_to();

    vmm.use_identity = false; // now phys_to_virt uses HHDM
    pmm::use_direct_map(hhdm_offset);
}

pub fn get_hhdm_offset() -> u64 {
    unsafe { HHDM_OFFSET }
}

/// Maps device memory into a dedicated kernel-only window using uncacheable
/// page attributes. MMIO is intentionally not assumed to be present in the RAM
/// direct map: PCI BARs are outside installed memory on many real machines.
pub unsafe fn map_mmio(physical_address: u64, size: usize) -> Result<*mut u8, &'static str> {
    if size == 0 {
        return Err("VMM: zero-length MMIO mapping");
    }
    let physical_base = physical_address & !(PAGE_SIZE - 1);
    let page_offset = physical_address - physical_base;
    let mapped_size = page_offset
        .checked_add(size as u64)
        .and_then(|bytes| bytes.checked_add(PAGE_SIZE - 1))
        .map(|bytes| bytes & !(PAGE_SIZE - 1))
        .ok_or("VMM: MMIO size overflow")?;
    let virtual_base = NEXT_MMIO_VIRTUAL
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |next| {
            next.checked_add(mapped_size)
                .filter(|end| *end <= MMIO_WINDOW_END)
        })
        .map_err(|_| "VMM: MMIO virtual window exhausted")?;
    let mut cr3: u64;
    core::arch::asm!("mov {}, cr3", out(reg) cr3, options(nostack, preserves_flags));
    let mut manager = VmmManager {
        pml4_phys: PhysAddr::new(cr3 & PTE_ADDR_MASK),
        hhdm_offset: HHDM_OFFSET,
        use_identity: false,
    };
    let mmio_flags = flags::WRITABLE
        | flags::WRITE_THROUGH
        | flags::CACHE_DISABLE
        | flags::NO_EXECUTE;
    let pages = mapped_size / PAGE_SIZE;
    for page in 0..pages {
        manager.map_page(
            VirtAddr::new(virtual_base + page * PAGE_SIZE),
            PhysAddr::new(physical_base + page * PAGE_SIZE),
            mmio_flags,
        )?;
    }
    Ok((virtual_base + page_offset) as *mut u8)
}

impl VmmManager {
    /// Maps a range of virtual memory to physical frames with a specific permission
    pub unsafe fn map_range(
        &mut self,
        mut virt: VirtAddr,
        mut phys: PhysAddr,
        size: u64,
        permission: PagePermission,
    ) -> Result<(), &'static str> {
        let pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
        let flags = match permission {
            PagePermission::ReadOnly => flags::PRESENT | flags::NO_EXECUTE,
            PagePermission::ReadWrite => flags::PRESENT | flags::WRITABLE | flags::NO_EXECUTE,
            PagePermission::ReadExecute => flags::PRESENT,
        };

        for _ in 0..pages {
            self.map_page(virt, phys, flags)?;
            virt += PAGE_SIZE;
            phys += PAGE_SIZE;
        }
        Ok(())
    }
}
#[no_mangle]
pub unsafe extern "C" fn memcmp(s1: *const u8, s2: *const u8, n: usize) -> i32 {
    let mut i = 0;
    while i < n {
        let a = *s1.add(i);
        let b = *s2.add(i);
        if a != b {
            return (a as i32) - (b as i32);
        }
        i += 1;
    }
    0
}

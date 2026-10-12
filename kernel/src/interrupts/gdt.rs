use alloc::alloc::{alloc_zeroed, Layout};
use core::arch::asm;
use core::cell::UnsafeCell;
use core::mem::size_of;
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

pub const KERNEL_CODE_SELECTOR: u16 = 0x08;
pub const KERNEL_DATA_SELECTOR: u16 = 0x10;
pub const USER_DATA_SELECTOR: u16 = 0x18 | 3;
pub const USER_CODE_SELECTOR: u16 = 0x20 | 3;
pub const TSS_SELECTOR: u16 = 0x28;
pub const MAX_DESCRIPTOR_CPUS: usize = 256;

const KERNEL_STACK_SIZE: usize = 32 * 1024;
const DOUBLE_FAULT_STACK_SIZE: usize = 16 * 1024;
const FAULT_STACK_SIZE: usize = 8 * 1024;

#[repr(C, packed)]
pub struct TaskStateSegment {
    reserved_1: u32,
    pub rsp: [u64; 3],
    reserved_2: u64,
    pub ist: [u64; 7],
    reserved_3: u64,
    reserved_4: u16,
    pub iomap_base: u16,
}

impl TaskStateSegment {
    pub const fn new() -> Self {
        Self {
            reserved_1: 0,
            rsp: [0; 3],
            reserved_2: 0,
            ist: [0; 7],
            reserved_3: 0,
            reserved_4: 0,
            iomap_base: size_of::<TaskStateSegment>() as u16,
        }
    }
}

#[repr(C, packed)]
struct GdtPointer {
    limit: u16,
    base: u64,
}

#[repr(C, align(64))]
struct CpuDescriptorState {
    gdt: UnsafeCell<[u64; 7]>,
    tss: UnsafeCell<TaskStateSegment>,
    kernel_stack_top: AtomicU64,
    initialized: AtomicBool,
}

unsafe impl Sync for CpuDescriptorState {}

impl CpuDescriptorState {
    const fn new() -> Self {
        Self {
            gdt: UnsafeCell::new([0; 7]),
            tss: UnsafeCell::new(TaskStateSegment::new()),
            kernel_stack_top: AtomicU64::new(0),
            initialized: AtomicBool::new(false),
        }
    }
}

static CPU_DESCRIPTORS: [CpuDescriptorState; MAX_DESCRIPTOR_CPUS] =
    [const { CpuDescriptorState::new() }; MAX_DESCRIPTOR_CPUS];

unsafe fn allocate_permanent_stack(size: usize) -> u64 {
    let layout = Layout::from_size_align(size, 16).expect("invalid privileged stack layout");
    let base = alloc_zeroed(layout);
    if base.is_null() {
        panic!("failed to allocate privileged CPU stack");
    }
    base as u64 + size as u64
}

/// Installs a private GDT, TSS, ring-transition stack, and exception stacks for
/// one CPU. The returned RSP0 stack is also used by the SYSCALL entry path.
pub unsafe fn init_cpu(cpu_id: usize) -> u64 {
    let state = CPU_DESCRIPTORS
        .get(cpu_id)
        .unwrap_or_else(|| panic!("CPU id exceeds descriptor table capacity"));

    if !state.initialized.swap(true, Ordering::AcqRel) {
        let kernel_stack_top = allocate_permanent_stack(KERNEL_STACK_SIZE);
        let df_stack_top = allocate_permanent_stack(DOUBLE_FAULT_STACK_SIZE);
        let gp_stack_top = allocate_permanent_stack(FAULT_STACK_SIZE);
        let pf_stack_top = allocate_permanent_stack(FAULT_STACK_SIZE);

        let tss = &mut *state.tss.get();
        tss.rsp[0] = kernel_stack_top;
        tss.ist[0] = df_stack_top;
        tss.ist[1] = gp_stack_top;
        tss.ist[2] = pf_stack_top;
        state
            .kernel_stack_top
            .store(kernel_stack_top, Ordering::Release);

        let gdt = &mut *state.gdt.get();
        gdt[0] = 0;
        gdt[1] = 0x00AF9A0000000000;
        gdt[2] = 0x00CF920000000000;
        gdt[3] = 0x00CFF20000000000;
        gdt[4] = 0x00AFFA0000000000;

        let tss_base = tss as *const _ as u64;
        let tss_limit = (size_of::<TaskStateSegment>() - 1) as u64;
        gdt[5] = (tss_limit & 0xffff)
            | ((tss_base & 0x00ff_ffff) << 16)
            | (0x89u64 << 40)
            | (((tss_limit >> 16) & 0xf) << 48)
            | (((tss_base >> 24) & 0xff) << 56);
        gdt[6] = tss_base >> 32;
    }

    let gdt = &*state.gdt.get();
    let pointer = GdtPointer {
        limit: (size_of::<[u64; 7]>() - 1) as u16,
        base: gdt.as_ptr() as u64,
    };
    asm!("lgdt [{0}]", in(reg) &pointer, options(readonly, nostack, preserves_flags));
    asm!(
        "push {code_sel}",
        "lea {tmp}, [2f + rip]",
        "push {tmp}",
        "retfq",
        "2:",
        "mov ax, {data_sel}",
        "mov ds, ax",
        "mov es, ax",
        "mov fs, ax",
        "mov gs, ax",
        "mov ss, ax",
        code_sel = const KERNEL_CODE_SELECTOR,
        data_sel = const KERNEL_DATA_SELECTOR,
        tmp = out(reg) _,
        options(preserves_flags)
    );
    asm!("ltr {0:x}", in(reg) TSS_SELECTOR, options(nostack, nomem, preserves_flags));
    state.kernel_stack_top.load(Ordering::Acquire)
}

/// Updates the ring-3 interrupt stack when the scheduler installs a task-specific
/// kernel stack. Passing zero restores the permanent per-CPU transition stack.
pub unsafe fn set_rsp0(cpu_id: usize, stack_top: u64) {
    let Some(state) = CPU_DESCRIPTORS.get(cpu_id) else {
        return;
    };
    let selected = if stack_top == 0 {
        state.kernel_stack_top.load(Ordering::Acquire)
    } else {
        stack_top
    };
    (*state.tss.get()).rsp[0] = selected;
    crate::interrupts::syscall::set_kernel_stack(selected);
}

pub fn permanent_kernel_stack(cpu_id: usize) -> Option<u64> {
    CPU_DESCRIPTORS.get(cpu_id).and_then(|state| {
        let value = state.kernel_stack_top.load(Ordering::Acquire);
        (value != 0).then_some(value)
    })
}

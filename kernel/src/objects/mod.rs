// src/objects/mod.rs

//! # Emuru Object Subsystem
//!
//! Rejects POSIX and VFS layers entirely. All system resources, hardware devices,
//! memory segments, and compute tasks are managed as unified, statically typed
//! objects backed by O(1) slabs and generation-tagged handles.

pub mod authority;
pub mod device;
pub mod display;
pub mod dma;
pub mod driver;
pub mod file;
pub mod gpu;
pub mod handle;
pub mod interrupt;
pub mod ipc;
pub mod memory;
pub mod process;
pub mod slab;
pub mod storage;
pub mod task;
pub mod waitset;

// Re-export primary types for clean, centralized kernel integration
pub use authority::{
    AccessDenial, AccessRequest, ApprovalRule, AuthorityError, AuthorityGrant, AuthorityRecord,
    CapabilityDescriptor, CapabilitySpace, CapabilityStatus, CapabilityToken, CompiledPolicy,
    DelegationDenial, DelegationRequest, OperationId, OwnerMask, OwnershipSet, PolicyDenial,
    PolicyId, PolicyPermit, PrincipalId, Rights, RuleDescription,
};
pub use device::{DeviceState, IoPortDevice, MmioDevice, TYPE_ID_IO_PORT, TYPE_ID_MMIO};
pub use display::{DisplayObject, TYPE_ID_DISPLAY};
pub use dma::{
    DmaAccessError, DmaBufferObject, DmaDirection, DmaDomainObject, DmaIsolation, DmaOwnership,
    TYPE_ID_DMA_BUFFER, TYPE_ID_DMA_DOMAIN,
};
pub use driver::{DriverObject, DriverState, TYPE_ID_DRIVER};
pub use file::{FileHandleObject, TYPE_ID_FILE_HANDLE};
pub use gpu::{
    DisplayLeaseObject, DisplayOutputObject, GpuAdapterObject, GpuBackendKind, GpuBufferObject,
    GpuBufferUsage, GpuContextObject, GpuEngineClass, GpuEngineMask, GpuFormat, GpuImageObject,
    GpuMemoryDomain, GpuPipelineKind, GpuPipelineObject, GpuQueueError, GpuQueueObject,
    GpuSubmissionPlanObject, GpuTimelineObject, SurfaceDamage, SurfaceError, SurfaceImageLease, SurfaceObject, TYPE_ID_DISPLAY_LEASE,
    TYPE_ID_DISPLAY_OUTPUT, TYPE_ID_GPU_ADAPTER, TYPE_ID_GPU_BUFFER, TYPE_ID_GPU_CONTEXT,
    TYPE_ID_GPU_IMAGE, TYPE_ID_GPU_PIPELINE, TYPE_ID_GPU_QUEUE, TYPE_ID_GPU_SUBMISSION_PLAN,
    TYPE_ID_GPU_TIMELINE, TYPE_ID_SURFACE,
};
pub use handle::{EmuruHandle, HandleValue, TypedHandle};
pub use interrupt::{InterruptObject, TYPE_ID_INTERRUPT};
pub use ipc::{
    ChannelMessage, ChannelObject, EventObject, IpcError, PipeObject, TYPE_ID_CHANNEL,
    TYPE_ID_EVENT, TYPE_ID_PIPE,
};
pub use memory::{
    MemoryFlags, MemoryResidency, PhysicalFrame, SharedMemoryExtent, SharedMemoryObject,
    VirtualRegion, TYPE_ID_PHYS_FRAME, TYPE_ID_SHARED_MEMORY, TYPE_ID_VIRT_REGION,
};
pub use process::{
    AddressSpaceObject, ProcessObject, ProcessState, UserAccess, TYPE_ID_ADDRESS_SPACE,
    TYPE_ID_PROCESS, USER_ADDRESS_BASE, USER_ADDRESS_SIZE,
};

/// Console is a kernel-owned singleton object represented by authority only;
/// its fixed type identifier still provides strict capability type checking.
pub const TYPE_ID_CONSOLE: u16 = 0x0400;
/// Kernel-owned singleton streams, represented by authority records.
pub const TYPE_ID_KEYBOARD_INPUT: u16 = 0x0401;
pub const TYPE_ID_ARK_BROKER: u16 = 0x0402;
/// The wall clock a clock driver may set (driver kit CLOCK_SET).
pub const TYPE_ID_SYSTEM_CLOCK: u16 = 0x0404;
/// The network stack: rights to bind UDP ports and open TCP connections.
pub const TYPE_ID_NETWORK_STACK: u16 = 0x0800;
/// One TCP connection; its capability is the connection.
pub const TYPE_ID_TCP_CONNECTION: u16 = 0x0801;
pub const TYPE_ID_TCP_LISTENER: u16 = 0x0802;
/// The right to look for topics and open them (see `topic.rs`).
pub const TYPE_ID_TOPIC_SPACE: u16 = 0x0900;
pub const TYPE_ID_TOPIC: u16 = 0x0901;
pub const TYPE_ID_PROCESS_LAUNCHER: u16 = 0x0403;
pub const TYPE_ID_ROOT_NAMESPACE: u16 = 0x0603;
pub use slab::{ChunkedObjectArena, ObjectArena};
pub use storage::{
    BlockDeviceObject, BlockDeviceState, BlockError, BlockFault, BlockGeometry, BlockTransport,
    ExternalBlockProvider, VolumeObject, TYPE_ID_BLOCK_DEVICE, TYPE_ID_FS_NODE, TYPE_ID_VOLUME,
};
pub use task::{CpuContext, SchedulingClass, Task, TaskState, TYPE_ID_TASK};
pub use waitset::{WaitSetObject, TYPE_ID_WAIT_SET};

// Handle type identifiers are part of the kernel ABI. Catch accidental
// aliases at compile time: an alias would let a capability for one object
// class pass the fast type check for another class.
const _: () = {
    let ids = [
        TYPE_ID_IO_PORT,
        TYPE_ID_MMIO,
        TYPE_ID_DMA_DOMAIN,
        TYPE_ID_DMA_BUFFER,
        TYPE_ID_INTERRUPT,
        TYPE_ID_BLOCK_DEVICE,
        TYPE_ID_PHYS_FRAME,
        TYPE_ID_VIRT_REGION,
        TYPE_ID_SHARED_MEMORY,
        TYPE_ID_ADDRESS_SPACE,
        TYPE_ID_TASK,
        TYPE_ID_PROCESS,
        TYPE_ID_CONSOLE,
        TYPE_ID_KEYBOARD_INPUT,
        TYPE_ID_ARK_BROKER,
        TYPE_ID_PROCESS_LAUNCHER,
        TYPE_ID_CHANNEL,
        TYPE_ID_PIPE,
        TYPE_ID_TOPIC_SPACE,
        TYPE_ID_TOPIC,
        TYPE_ID_TCP_LISTENER,
        TYPE_ID_EVENT,
        TYPE_ID_WAIT_SET,
        TYPE_ID_DRIVER,
        TYPE_ID_VOLUME,
        TYPE_ID_FS_NODE,
        TYPE_ID_FILE_HANDLE,
        TYPE_ID_ROOT_NAMESPACE,
        TYPE_ID_DISPLAY,
        TYPE_ID_GPU_ADAPTER,
        TYPE_ID_GPU_CONTEXT,
        TYPE_ID_GPU_BUFFER,
        TYPE_ID_GPU_IMAGE,
        TYPE_ID_GPU_QUEUE,
        TYPE_ID_GPU_PIPELINE,
        TYPE_ID_GPU_SUBMISSION_PLAN,
        TYPE_ID_GPU_TIMELINE,
        TYPE_ID_SURFACE,
        TYPE_ID_DISPLAY_OUTPUT,
        TYPE_ID_DISPLAY_LEASE,
    ];
    let mut left = 0;
    while left < ids.len() {
        let mut right = left + 1;
        while right < ids.len() {
            assert!(ids[left] != ids[right], "duplicate Emuru object type id");
            right += 1;
        }
        left += 1;
    }
};

/// Core compile-time trait enforced on all Emuru system objects.
///
/// By enforcing static polymorphism through this trait rather than dynamic
/// dispatch (`dyn`), Emuru eliminates runtime vtable lookups and cache misses
/// in the critical execution path.
pub trait EmuruObject: Send + Sync {
    /// The unique compile-time Type ID for this specific object class.
    const TYPE_ID: u16;

    /// Invoked deterministically upon slot deallocation.
    /// Cleans up internal bindings, unmaps VMM pages, and releases underlying hardware resources.
    fn destroy(&mut self);
}

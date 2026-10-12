//! Typed GPU resources shared by software, virtual, and native backends.
//!
//! These objects deliberately describe resources rather than a vendor command
//! stream.  Backends translate an immutable, prevalidated submission plan into
//! hardware packets off the syscall hot path.

use crate::objects::{EmuruHandle, EmuruObject, PrincipalId};
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU8, AtomicU64, Ordering};

pub const TYPE_ID_GPU_ADAPTER: u16 = 0x0701;
pub const TYPE_ID_GPU_CONTEXT: u16 = 0x0702;
pub const TYPE_ID_GPU_BUFFER: u16 = 0x0703;
pub const TYPE_ID_GPU_IMAGE: u16 = 0x0704;
pub const TYPE_ID_GPU_QUEUE: u16 = 0x0705;
pub const TYPE_ID_GPU_PIPELINE: u16 = 0x0706;
pub const TYPE_ID_GPU_SUBMISSION_PLAN: u16 = 0x0707;
pub const TYPE_ID_GPU_TIMELINE: u16 = 0x0708;
pub const TYPE_ID_SURFACE: u16 = 0x0709;
pub const TYPE_ID_DISPLAY_OUTPUT: u16 = 0x070a;
pub const TYPE_ID_DISPLAY_LEASE: u16 = 0x070b;

pub const MAX_GPU_BINDINGS: u16 = 32;
pub const MAX_GPU_TIMELINE_WAITS: u8 = 8;
pub const MAX_GPU_TIMELINE_SIGNALS: u8 = 8;
pub const MAX_SURFACE_IMAGES: usize = 3;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum GpuBackendKind {
    Software = 0,
    Virtio = 1,
    Native = 2,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum GpuEngineClass {
    Graphics = 1,
    Compute = 2,
    Transfer = 3,
    Present = 4,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(transparent)]
pub struct GpuEngineMask(u8);

impl GpuEngineMask {
    pub const NONE: Self = Self(0);
    pub const GRAPHICS: Self = Self(1 << 0);
    pub const COMPUTE: Self = Self(1 << 1);
    pub const TRANSFER: Self = Self(1 << 2);
    pub const PRESENT: Self = Self(1 << 3);

    pub const fn bits(self) -> u8 {
        self.0
    }

    pub const fn contains(self, required: Self) -> bool {
        self.0 & required.0 == required.0
    }

    pub const fn supports(self, class: GpuEngineClass) -> bool {
        let required = match class {
            GpuEngineClass::Graphics => Self::GRAPHICS,
            GpuEngineClass::Compute => Self::COMPUTE,
            GpuEngineClass::Transfer => Self::TRANSFER,
            GpuEngineClass::Present => Self::PRESENT,
        };
        self.contains(required)
    }
}

impl core::ops::BitOr for GpuEngineMask {
    type Output = Self;

    fn bitor(self, rhs: Self) -> Self::Output {
        Self(self.0 | rhs.0)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum GpuMemoryDomain {
    System = 1,
    DeviceLocal = 2,
    Upload = 3,
    Readback = 4,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(transparent)]
pub struct GpuBufferUsage(u32);

impl GpuBufferUsage {
    pub const NONE: Self = Self(0);
    pub const TRANSFER_SOURCE: Self = Self(1 << 0);
    pub const TRANSFER_DESTINATION: Self = Self(1 << 1);
    pub const VERTEX: Self = Self(1 << 2);
    pub const INDEX: Self = Self(1 << 3);
    pub const UNIFORM: Self = Self(1 << 4);
    pub const STORAGE: Self = Self(1 << 5);
    pub const IMAGE: Self = Self(1 << 6);
    pub const SCANOUT: Self = Self(1 << 7);

    pub const fn bits(self) -> u32 {
        self.0
    }

    pub const fn contains(self, required: Self) -> bool {
        self.0 & required.0 == required.0
    }
}

impl core::ops::BitOr for GpuBufferUsage {
    type Output = Self;

    fn bitor(self, rhs: Self) -> Self::Output {
        Self(self.0 | rhs.0)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum GpuFormat {
    Bgra8Srgb = 1,
    Rgba8Srgb = 2,
    Bgra8Unorm = 3,
    Rgba8Unorm = 4,
    R8Unorm = 5,
}

impl GpuFormat {
    pub const fn bytes_per_pixel(self) -> u32 {
        match self {
            Self::R8Unorm => 1,
            _ => 4,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum GpuPipelineKind {
    Graphics = 1,
    Compute = 2,
}

pub struct GpuAdapterObject {
    id: u64,
    backend: GpuBackendKind,
    engines: GpuEngineMask,
    max_buffer_bytes: u64,
    max_image_dimension: u32,
    reset_generation: AtomicU64,
    active: AtomicBool,
}

impl core::fmt::Debug for GpuAdapterObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("GpuAdapterObject")
            .field("id", &self.id)
            .field("backend", &self.backend)
            .field("engines", &self.engines)
            .field("max_buffer_bytes", &self.max_buffer_bytes)
            .field("max_image_dimension", &self.max_image_dimension)
            .field("reset_generation", &self.reset_generation())
            .field("active", &self.is_active())
            .finish()
    }
}

impl GpuAdapterObject {
    pub fn new(
        id: u64,
        backend: GpuBackendKind,
        engines: GpuEngineMask,
        max_buffer_bytes: u64,
        max_image_dimension: u32,
    ) -> Option<Self> {
        if id == 0
            || engines == GpuEngineMask::NONE
            || max_buffer_bytes == 0
            || max_image_dimension == 0
        {
            return None;
        }
        Some(Self {
            id,
            backend,
            engines,
            max_buffer_bytes,
            max_image_dimension,
            reset_generation: AtomicU64::new(1),
            active: AtomicBool::new(true),
        })
    }

    pub const fn id(&self) -> u64 {
        self.id
    }
    pub const fn backend(&self) -> GpuBackendKind {
        self.backend
    }
    pub const fn engines(&self) -> GpuEngineMask {
        self.engines
    }
    pub const fn max_buffer_bytes(&self) -> u64 {
        self.max_buffer_bytes
    }
    pub const fn max_image_dimension(&self) -> u32 {
        self.max_image_dimension
    }
    pub fn reset_generation(&self) -> u64 {
        self.reset_generation.load(Ordering::Acquire)
    }
    pub fn is_active(&self) -> bool {
        self.active.load(Ordering::Acquire)
    }

    pub fn mark_reset(&self) -> u64 {
        self.reset_generation.fetch_add(1, Ordering::AcqRel) + 1
    }
}

impl EmuruObject for GpuAdapterObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_ADAPTER;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
        self.mark_reset();
    }
}

pub struct GpuContextObject {
    adapter: EmuruHandle,
    owner: PrincipalId,
    memory_budget: u64,
    resident_bytes: AtomicU64,
    adapter_generation: u64,
    active: AtomicBool,
}

impl core::fmt::Debug for GpuContextObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("GpuContextObject")
            .field("adapter", &self.adapter)
            .field("owner", &self.owner)
            .field("memory_budget", &self.memory_budget)
            .field("resident_bytes", &self.resident_bytes())
            .field("adapter_generation", &self.adapter_generation)
            .field("active", &self.is_active())
            .finish()
    }
}

impl GpuContextObject {
    pub fn new(
        adapter: EmuruHandle,
        owner: PrincipalId,
        memory_budget: u64,
        adapter_generation: u64,
    ) -> Option<Self> {
        if adapter.type_id() != TYPE_ID_GPU_ADAPTER || memory_budget == 0 || adapter_generation == 0
        {
            return None;
        }
        Some(Self {
            adapter,
            owner,
            memory_budget,
            resident_bytes: AtomicU64::new(0),
            adapter_generation,
            active: AtomicBool::new(true),
        })
    }

    pub const fn adapter(&self) -> EmuruHandle {
        self.adapter
    }
    pub const fn owner(&self) -> PrincipalId {
        self.owner
    }
    pub const fn memory_budget(&self) -> u64 {
        self.memory_budget
    }
    pub const fn adapter_generation(&self) -> u64 {
        self.adapter_generation
    }
    pub fn resident_bytes(&self) -> u64 {
        self.resident_bytes.load(Ordering::Acquire)
    }
    pub fn is_active(&self) -> bool {
        self.active.load(Ordering::Acquire)
    }

    pub fn reserve(&self, bytes: u64) -> bool {
        if bytes == 0 || !self.is_active() {
            return false;
        }
        self.resident_bytes
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
                current
                    .checked_add(bytes)
                    .filter(|next| *next <= self.memory_budget)
            })
            .is_ok()
    }

    pub fn release(&self, bytes: u64) {
        let previous = self.resident_bytes.fetch_sub(bytes, Ordering::AcqRel);
        debug_assert!(previous >= bytes);
    }
}

impl EmuruObject for GpuContextObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_CONTEXT;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
    }
}

pub struct GpuBufferObject {
    context: EmuruHandle,
    bytes: u64,
    alignment: u32,
    usage: GpuBufferUsage,
    domain: GpuMemoryDomain,
    active: AtomicBool,
}

impl core::fmt::Debug for GpuBufferObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("GpuBufferObject")
            .field("context", &self.context)
            .field("bytes", &self.bytes)
            .field("alignment", &self.alignment)
            .field("usage", &self.usage)
            .field("domain", &self.domain)
            .field("active", &self.is_active())
            .finish()
    }
}

impl GpuBufferObject {
    pub fn new(
        context: EmuruHandle,
        bytes: u64,
        alignment: u32,
        usage: GpuBufferUsage,
        domain: GpuMemoryDomain,
    ) -> Option<Self> {
        if context.type_id() != TYPE_ID_GPU_CONTEXT
            || bytes == 0
            || alignment < 4
            || alignment > 2 * 1024 * 1024
            || !alignment.is_power_of_two()
            || usage == GpuBufferUsage::NONE
        {
            return None;
        }
        Some(Self {
            context,
            bytes,
            alignment,
            usage,
            domain,
            active: AtomicBool::new(true),
        })
    }

    pub const fn context(&self) -> EmuruHandle {
        self.context
    }
    pub const fn bytes(&self) -> u64 {
        self.bytes
    }
    pub const fn alignment(&self) -> u32 {
        self.alignment
    }
    pub const fn usage(&self) -> GpuBufferUsage {
        self.usage
    }
    pub const fn domain(&self) -> GpuMemoryDomain {
        self.domain
    }
    pub fn is_active(&self) -> bool {
        self.active.load(Ordering::Acquire)
    }
}

impl EmuruObject for GpuBufferObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_BUFFER;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
    }
}

#[derive(Debug)]
pub struct GpuImageObject {
    context: EmuruHandle,
    buffer: EmuruHandle,
    width: u32,
    height: u32,
    stride: u32,
    format: GpuFormat,
    active: bool,
}

impl GpuImageObject {
    pub fn new(
        context: EmuruHandle,
        buffer: EmuruHandle,
        buffer_bytes: u64,
        width: u32,
        height: u32,
        stride: u32,
        format: GpuFormat,
    ) -> Option<Self> {
        let minimum_stride = width.checked_mul(format.bytes_per_pixel())?;
        let required = (stride as u64).checked_mul(height as u64)?;
        if context.type_id() != TYPE_ID_GPU_CONTEXT
            || buffer.type_id() != TYPE_ID_GPU_BUFFER
            || width == 0
            || height == 0
            || stride < minimum_stride
            || required > buffer_bytes
        {
            return None;
        }
        Some(Self {
            context,
            buffer,
            width,
            height,
            stride,
            format,
            active: true,
        })
    }

    pub const fn context(&self) -> EmuruHandle {
        self.context
    }
    pub const fn buffer(&self) -> EmuruHandle {
        self.buffer
    }
    pub const fn width(&self) -> u32 {
        self.width
    }
    pub const fn height(&self) -> u32 {
        self.height
    }
    pub const fn stride(&self) -> u32 {
        self.stride
    }
    pub const fn format(&self) -> GpuFormat {
        self.format
    }
}

impl EmuruObject for GpuImageObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_IMAGE;

    fn destroy(&mut self) {
        self.active = false;
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GpuQueueError {
    Inactive,
    InvalidSequence,
    Full,
    InvalidCompletion,
}

pub struct GpuQueueObject {
    context: EmuruHandle,
    engine: GpuEngineClass,
    depth: u32,
    submitted: AtomicU64,
    completed: AtomicU64,
    active: AtomicBool,
}

impl core::fmt::Debug for GpuQueueObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("GpuQueueObject")
            .field("context", &self.context)
            .field("engine", &self.engine)
            .field("depth", &self.depth)
            .field("submitted", &self.submitted())
            .field("completed", &self.completed())
            .finish()
    }
}

impl GpuQueueObject {
    pub fn new(context: EmuruHandle, engine: GpuEngineClass, depth: u32) -> Option<Self> {
        if context.type_id() != TYPE_ID_GPU_CONTEXT || !(2..=4096).contains(&depth) {
            return None;
        }
        Some(Self {
            context,
            engine,
            depth,
            submitted: AtomicU64::new(0),
            completed: AtomicU64::new(0),
            active: AtomicBool::new(true),
        })
    }

    pub const fn context(&self) -> EmuruHandle {
        self.context
    }
    pub const fn engine(&self) -> GpuEngineClass {
        self.engine
    }
    pub const fn depth(&self) -> u32 {
        self.depth
    }
    pub fn submitted(&self) -> u64 {
        self.submitted.load(Ordering::Acquire)
    }
    pub fn completed(&self) -> u64 {
        self.completed.load(Ordering::Acquire)
    }

    pub fn try_submit(&self, sequence: u64) -> Result<(), GpuQueueError> {
        if !self.active.load(Ordering::Acquire) {
            return Err(GpuQueueError::Inactive);
        }
        let submitted = self.submitted.load(Ordering::Acquire);
        let completed = self.completed.load(Ordering::Acquire);
        if sequence == 0 || sequence != submitted.wrapping_add(1) {
            return Err(GpuQueueError::InvalidSequence);
        }
        if submitted.saturating_sub(completed) >= self.depth as u64 {
            return Err(GpuQueueError::Full);
        }
        self.submitted
            .compare_exchange(submitted, sequence, Ordering::AcqRel, Ordering::Acquire)
            .map(|_| ())
            .map_err(|_| GpuQueueError::InvalidSequence)
    }

    pub fn complete(&self, sequence: u64) -> Result<(), GpuQueueError> {
        let submitted = self.submitted.load(Ordering::Acquire);
        self.completed
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |completed| {
                (sequence >= completed && sequence <= submitted).then_some(sequence)
            })
            .map(|_| ())
            .map_err(|_| GpuQueueError::InvalidCompletion)
    }
}

impl EmuruObject for GpuQueueObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_QUEUE;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
    }
}

#[derive(Debug)]
pub struct GpuPipelineObject {
    context: EmuruHandle,
    kind: GpuPipelineKind,
    layout_hash: u64,
    code_hash: u64,
    active: bool,
}

impl GpuPipelineObject {
    pub fn new(
        context: EmuruHandle,
        kind: GpuPipelineKind,
        layout_hash: u64,
        code_hash: u64,
    ) -> Option<Self> {
        if context.type_id() != TYPE_ID_GPU_CONTEXT || layout_hash == 0 || code_hash == 0 {
            return None;
        }
        Some(Self {
            context,
            kind,
            layout_hash,
            code_hash,
            active: true,
        })
    }

    pub const fn context(&self) -> EmuruHandle {
        self.context
    }
    pub const fn kind(&self) -> GpuPipelineKind {
        self.kind
    }
    pub const fn layout_hash(&self) -> u64 {
        self.layout_hash
    }
    pub const fn code_hash(&self) -> u64 {
        self.code_hash
    }
}

impl EmuruObject for GpuPipelineObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_PIPELINE;

    fn destroy(&mut self) {
        self.active = false;
    }
}

#[derive(Debug)]
pub struct GpuSubmissionPlanObject {
    queue: EmuruHandle,
    pipeline: EmuruHandle,
    max_bindings: u16,
    max_waits: u8,
    max_signals: u8,
    layout_hash: u64,
    active: bool,
}

impl GpuSubmissionPlanObject {
    pub fn new(
        queue: EmuruHandle,
        pipeline: EmuruHandle,
        max_bindings: u16,
        max_waits: u8,
        max_signals: u8,
        layout_hash: u64,
    ) -> Option<Self> {
        if queue.type_id() != TYPE_ID_GPU_QUEUE
            || pipeline.type_id() != TYPE_ID_GPU_PIPELINE
            || max_bindings == 0
            || max_bindings > MAX_GPU_BINDINGS
            || max_waits > MAX_GPU_TIMELINE_WAITS
            || max_signals > MAX_GPU_TIMELINE_SIGNALS
            || layout_hash == 0
        {
            return None;
        }
        Some(Self {
            queue,
            pipeline,
            max_bindings,
            max_waits,
            max_signals,
            layout_hash,
            active: true,
        })
    }

    pub const fn queue(&self) -> EmuruHandle {
        self.queue
    }
    pub const fn pipeline(&self) -> EmuruHandle {
        self.pipeline
    }
    pub const fn max_bindings(&self) -> u16 {
        self.max_bindings
    }
    pub const fn max_waits(&self) -> u8 {
        self.max_waits
    }
    pub const fn max_signals(&self) -> u8 {
        self.max_signals
    }
    pub const fn layout_hash(&self) -> u64 {
        self.layout_hash
    }
}

impl EmuruObject for GpuSubmissionPlanObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_SUBMISSION_PLAN;

    fn destroy(&mut self) {
        self.active = false;
    }
}

pub struct GpuTimelineObject {
    context: EmuruHandle,
    value: AtomicU64,
    active: AtomicBool,
}

impl core::fmt::Debug for GpuTimelineObject {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("GpuTimelineObject")
            .field("context", &self.context)
            .field("value", &self.value())
            .finish()
    }
}

impl GpuTimelineObject {
    pub fn new(context: EmuruHandle, initial_value: u64) -> Option<Self> {
        if context.type_id() != TYPE_ID_GPU_CONTEXT {
            return None;
        }
        Some(Self {
            context,
            value: AtomicU64::new(initial_value),
            active: AtomicBool::new(true),
        })
    }

    pub const fn context(&self) -> EmuruHandle {
        self.context
    }
    pub fn value(&self) -> u64 {
        self.value.load(Ordering::Acquire)
    }

    pub fn signal(&self, value: u64) -> bool {
        if !self.active.load(Ordering::Acquire) {
            return false;
        }
        self.value
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |current| {
                (value > current).then_some(value)
            })
            .is_ok()
    }
}

impl EmuruObject for GpuTimelineObject {
    const TYPE_ID: u16 = TYPE_ID_GPU_TIMELINE;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SurfaceError {
    Inactive,
    NoFreeImage,
    InvalidImage,
    StaleAcquire,
    InvalidSequence,
    InvalidState,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SurfaceImageLease {
    pub index: u8,
    pub image: EmuruHandle,
    pub acquire_id: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SurfaceDamage {
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
}

const SURFACE_IMAGE_FREE: u8 = 0;
const SURFACE_IMAGE_ACQUIRED: u8 = 1;
const SURFACE_IMAGE_QUEUED: u8 = 2;
const SURFACE_IMAGE_SCANNING: u8 = 3;

#[derive(Debug)]
pub struct SurfaceObject {
    owner: PrincipalId,
    width: u32,
    height: u32,
    format: GpuFormat,
    images: [EmuruHandle; MAX_SURFACE_IMAGES],
    image_count: u8,
    image_states: [AtomicU8; MAX_SURFACE_IMAGES],
    image_acquires: [AtomicU64; MAX_SURFACE_IMAGES],
    image_presents: [AtomicU64; MAX_SURFACE_IMAGES],
    damage_x: [AtomicU32; MAX_SURFACE_IMAGES],
    damage_y: [AtomicU32; MAX_SURFACE_IMAGES],
    damage_width: [AtomicU32; MAX_SURFACE_IMAGES],
    damage_height: [AtomicU32; MAX_SURFACE_IMAGES],
    next_image: AtomicU8,
    next_acquire: AtomicU64,
    submitted: AtomicU64,
    completed: AtomicU64,
    active: AtomicBool,
}

impl SurfaceObject {
    pub fn new(
        owner: PrincipalId,
        width: u32,
        height: u32,
        format: GpuFormat,
        images: &[EmuruHandle],
    ) -> Option<Self> {
        if width == 0 || height == 0 || images.len() < 2 || images.len() > MAX_SURFACE_IMAGES {
            return None;
        }
        let mut stored = [EmuruHandle::INVALID; MAX_SURFACE_IMAGES];
        for (index, image) in images.iter().copied().enumerate() {
            if image.type_id() != TYPE_ID_GPU_IMAGE || images[..index].contains(&image) {
                return None;
            }
            stored[index] = image;
        }
        Some(Self {
            owner,
            width,
            height,
            format,
            images: stored,
            image_count: images.len() as u8,
            image_states: core::array::from_fn(|_| AtomicU8::new(SURFACE_IMAGE_FREE)),
            image_acquires: core::array::from_fn(|_| AtomicU64::new(0)),
            image_presents: core::array::from_fn(|_| AtomicU64::new(0)),
            damage_x: core::array::from_fn(|_| AtomicU32::new(0)),
            damage_y: core::array::from_fn(|_| AtomicU32::new(0)),
            damage_width: core::array::from_fn(|_| AtomicU32::new(0)),
            damage_height: core::array::from_fn(|_| AtomicU32::new(0)),
            next_image: AtomicU8::new(0),
            next_acquire: AtomicU64::new(1),
            submitted: AtomicU64::new(0),
            completed: AtomicU64::new(0),
            active: AtomicBool::new(true),
        })
    }

    pub const fn owner(&self) -> PrincipalId {
        self.owner
    }
    pub const fn width(&self) -> u32 {
        self.width
    }
    pub const fn height(&self) -> u32 {
        self.height
    }
    pub const fn format(&self) -> GpuFormat {
        self.format
    }
    pub fn images(&self) -> &[EmuruHandle] {
        &self.images[..self.image_count as usize]
    }

    pub fn acquire_image(&self) -> Result<SurfaceImageLease, SurfaceError> {
        if !self.active.load(Ordering::Acquire) {
            return Err(SurfaceError::Inactive);
        }
        let start = self.next_image.fetch_add(1, Ordering::Relaxed) as usize;
        for offset in 0..self.image_count as usize {
            let index = (start + offset) % self.image_count as usize;
            if self.image_states[index]
                .compare_exchange(
                    SURFACE_IMAGE_FREE,
                    SURFACE_IMAGE_ACQUIRED,
                    Ordering::AcqRel,
                    Ordering::Acquire,
                )
                .is_ok()
            {
                let acquire_id = self.next_acquire.fetch_add(1, Ordering::Relaxed).max(1);
                self.image_acquires[index].store(acquire_id, Ordering::Release);
                return Ok(SurfaceImageLease {
                    index: index as u8,
                    image: self.images[index],
                    acquire_id,
                });
            }
        }
        Err(SurfaceError::NoFreeImage)
    }

    pub fn release_image(&self, lease: SurfaceImageLease) -> Result<(), SurfaceError> {
        let index = self.validate_lease(lease)?;
        self.image_states[index]
            .compare_exchange(
                SURFACE_IMAGE_ACQUIRED,
                SURFACE_IMAGE_FREE,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map(|_| ())
            .map_err(|_| SurfaceError::InvalidState)
    }

    pub fn queue_present(
        &self,
        lease: SurfaceImageLease,
        sequence: u64,
        damage: SurfaceDamage,
    ) -> Result<(), SurfaceError> {
        let index = self.validate_lease(lease)?;
        if damage.width == 0
            || damage.height == 0
            || damage
                .x
                .checked_add(damage.width)
                .is_none_or(|right| right > self.width)
            || damage
                .y
                .checked_add(damage.height)
                .is_none_or(|bottom| bottom > self.height)
        {
            return Err(SurfaceError::InvalidImage);
        }
        let submitted = self.submitted.load(Ordering::Acquire);
        if sequence == 0 || sequence != submitted.wrapping_add(1) {
            return Err(SurfaceError::InvalidSequence);
        }
        self.image_states[index]
            .compare_exchange(
                SURFACE_IMAGE_ACQUIRED,
                SURFACE_IMAGE_QUEUED,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| SurfaceError::InvalidState)?;
        if self
            .submitted
            .compare_exchange(submitted, sequence, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            self.image_states[index].store(SURFACE_IMAGE_ACQUIRED, Ordering::Release);
            return Err(SurfaceError::InvalidSequence);
        }
        self.damage_x[index].store(damage.x, Ordering::Relaxed);
        self.damage_y[index].store(damage.y, Ordering::Relaxed);
        self.damage_width[index].store(damage.width, Ordering::Relaxed);
        self.damage_height[index].store(damage.height, Ordering::Relaxed);
        self.image_presents[index].store(sequence, Ordering::Release);
        Ok(())
    }

    pub fn begin_next_present(
        &self,
    ) -> Result<(u8, EmuruHandle, u64, SurfaceDamage), SurfaceError> {
        if !self.active.load(Ordering::Acquire) {
            return Err(SurfaceError::Inactive);
        }
        let target = self.completed.load(Ordering::Acquire).wrapping_add(1);
        for index in 0..self.image_count as usize {
            if self.image_presents[index].load(Ordering::Acquire) == target
                && self.image_states[index]
                    .compare_exchange(
                        SURFACE_IMAGE_QUEUED,
                        SURFACE_IMAGE_SCANNING,
                        Ordering::AcqRel,
                        Ordering::Acquire,
                    )
                    .is_ok()
            {
                let damage = SurfaceDamage {
                    x: self.damage_x[index].load(Ordering::Relaxed),
                    y: self.damage_y[index].load(Ordering::Relaxed),
                    width: self.damage_width[index].load(Ordering::Relaxed),
                    height: self.damage_height[index].load(Ordering::Relaxed),
                };
                return Ok((index as u8, self.images[index], target, damage));
            }
        }
        Err(SurfaceError::InvalidSequence)
    }

    pub fn complete_present(&self, index: u8, sequence: u64) -> Result<(), SurfaceError> {
        let index = index as usize;
        if index >= self.image_count as usize
            || self.image_presents[index].load(Ordering::Acquire) != sequence
            || sequence != self.completed.load(Ordering::Acquire).wrapping_add(1)
        {
            return Err(SurfaceError::InvalidSequence);
        }
        self.image_states[index]
            .compare_exchange(
                SURFACE_IMAGE_SCANNING,
                SURFACE_IMAGE_FREE,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| SurfaceError::InvalidState)?;
        self.completed.store(sequence, Ordering::Release);
        Ok(())
    }

    pub fn submitted(&self) -> u64 {
        self.submitted.load(Ordering::Acquire)
    }

    pub fn completed(&self) -> u64 {
        self.completed.load(Ordering::Acquire)
    }

    fn validate_lease(&self, lease: SurfaceImageLease) -> Result<usize, SurfaceError> {
        if !self.active.load(Ordering::Acquire) {
            return Err(SurfaceError::Inactive);
        }
        let index = lease.index as usize;
        if index >= self.image_count as usize || self.images[index] != lease.image {
            return Err(SurfaceError::InvalidImage);
        }
        if lease.acquire_id == 0
            || self.image_acquires[index].load(Ordering::Acquire) != lease.acquire_id
        {
            return Err(SurfaceError::StaleAcquire);
        }
        Ok(index)
    }
}

impl EmuruObject for SurfaceObject {
    const TYPE_ID: u16 = TYPE_ID_SURFACE;

    fn destroy(&mut self) {
        self.active.store(false, Ordering::Release);
        for state in &self.image_states {
            state.store(SURFACE_IMAGE_FREE, Ordering::Release);
        }
        self.image_count = 0;
    }
}

#[derive(Debug)]
pub struct DisplayOutputObject {
    adapter: EmuruHandle,
    width: u32,
    height: u32,
    refresh_millihz: u32,
    format: GpuFormat,
    active: bool,
}

impl DisplayOutputObject {
    pub fn new(
        adapter: EmuruHandle,
        width: u32,
        height: u32,
        refresh_millihz: u32,
        format: GpuFormat,
    ) -> Option<Self> {
        if adapter.type_id() != TYPE_ID_GPU_ADAPTER
            || width == 0
            || height == 0
            || refresh_millihz == 0
        {
            return None;
        }
        Some(Self {
            adapter,
            width,
            height,
            refresh_millihz,
            format,
            active: true,
        })
    }

    pub const fn adapter(&self) -> EmuruHandle {
        self.adapter
    }
    pub const fn width(&self) -> u32 {
        self.width
    }
    pub const fn height(&self) -> u32 {
        self.height
    }
    pub const fn refresh_millihz(&self) -> u32 {
        self.refresh_millihz
    }
    pub const fn format(&self) -> GpuFormat {
        self.format
    }
}

impl EmuruObject for DisplayOutputObject {
    const TYPE_ID: u16 = TYPE_ID_DISPLAY_OUTPUT;

    fn destroy(&mut self) {
        self.active = false;
    }
}

#[derive(Debug)]
pub struct DisplayLeaseObject {
    output: EmuruHandle,
    holder: PrincipalId,
    epoch: u64,
    active: bool,
}

impl DisplayLeaseObject {
    pub fn new(output: EmuruHandle, holder: PrincipalId, epoch: u64) -> Option<Self> {
        if output.type_id() != TYPE_ID_DISPLAY_OUTPUT || epoch == 0 {
            return None;
        }
        Some(Self {
            output,
            holder,
            epoch,
            active: true,
        })
    }

    pub const fn output(&self) -> EmuruHandle {
        self.output
    }
    pub const fn holder(&self) -> PrincipalId {
        self.holder
    }
    pub const fn epoch(&self) -> u64 {
        self.epoch
    }
}

impl EmuruObject for DisplayLeaseObject {
    const TYPE_ID: u16 = TYPE_ID_DISPLAY_LEASE;

    fn destroy(&mut self) {
        self.active = false;
    }
}

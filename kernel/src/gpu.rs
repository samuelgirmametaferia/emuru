//! Hardware-independent GPU broker and submission ABI.
//!
//! The initial backend is the firmware framebuffer software renderer.  The
//! same adapter/output description and fixed submission format are retained
//! when virtio-gpu or a native adapter is installed.

use crate::objects::{
    AuthorityRecord, CapabilityToken, ChunkedObjectArena, DisplayOutputObject, EmuruHandle,
    GpuAdapterObject, GpuBackendKind, GpuBufferObject,
    GpuBufferUsage, GpuContextObject, GpuEngineClass, GpuEngineMask, GpuFormat, GpuImageObject,
    GpuMemoryDomain, GpuPipelineKind, GpuPipelineObject, GpuQueueError, GpuQueueObject,
    GpuSubmissionPlanObject, GpuTimelineObject, MemoryFlags, MemoryResidency, PolicyId,
    PrincipalId, Rights, SharedMemoryObject, SurfaceDamage, SurfaceImageLease, SurfaceObject,
    TypedHandle, TYPE_ID_GPU_ADAPTER,
    TYPE_ID_GPU_BUFFER, TYPE_ID_GPU_CONTEXT, TYPE_ID_GPU_IMAGE, TYPE_ID_GPU_PIPELINE,
    TYPE_ID_GPU_QUEUE, TYPE_ID_SURFACE,
};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use alloc::collections::BTreeMap;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};

pub const GPU_SUBMIT_OPERATION: u8 = 1;

pub const GPU_RIGHT_ADAPTER_QUERY: u64 = 1 << 0;
pub const GPU_RIGHT_CONTEXT_CREATE: u64 = 1 << 1;
pub const GPU_RIGHT_BUFFER_ALLOCATE: u64 = 1 << 2;
pub const GPU_RIGHT_BUFFER_MAP: u64 = 1 << 3;
pub const GPU_RIGHT_PIPELINE_CREATE: u64 = 1 << 4;
pub const GPU_RIGHT_SUBMIT: u64 = 1 << 5;
pub const GPU_RIGHT_WAIT: u64 = 1 << 6;
pub const GPU_RIGHT_PRESENT: u64 = 1 << 7;
pub const GPU_RIGHT_MODESET: u64 = 1 << 8;
pub const GPU_RIGHT_EXPORT: u64 = 1 << 9;

pub const SURFACE_CREATE_OPERATION: u8 = 1;
pub const SURFACE_ACQUIRE_OPERATION: u8 = 2;
pub const SURFACE_PRESENT_OPERATION: u8 = 3;
pub const SURFACE_RELEASE_OPERATION: u8 = 4;
pub const SURFACE_CONFIGURE_OPERATION: u8 = 5;
pub const GPU_TELEMETRY_OPERATION: u8 = 6;
pub const SURFACE_CREATE_RIGHTS: u64 =
    GPU_RIGHT_CONTEXT_CREATE | GPU_RIGHT_BUFFER_ALLOCATE | GPU_RIGHT_BUFFER_MAP;
pub const SURFACE_COMPOSITOR_RIGHTS: u64 =
    SURFACE_CREATE_RIGHTS | GPU_RIGHT_MODESET | GPU_RIGHT_ADAPTER_QUERY;
pub const SURFACE_RIGHT_ACQUIRE: u64 = 1 << 0;
pub const SURFACE_RIGHT_PRESENT: u64 = 1 << 1;
pub const SURFACE_RIGHT_CONFIGURE: u64 = 1 << 2;
pub const SURFACE_RIGHT_FOCUS_ADMIN: u64 = 1 << 3;
pub const SURFACE_RIGHTS: u64 =
    SURFACE_RIGHT_ACQUIRE | SURFACE_RIGHT_PRESENT | SURFACE_RIGHT_CONFIGURE;
pub const SURFACE_FLAG_VISIBLE: u16 = 1 << 0;
pub const SURFACE_FLAG_OPAQUE: u16 = 1 << 1;
pub const SURFACE_FLAG_FOCUSABLE: u16 = 1 << 2;
pub const SURFACE_FLAG_REQUEST_FOCUS: u16 = 1 << 3;
pub const SURFACE_VALID_FLAGS: u16 = SURFACE_FLAG_VISIBLE
    | SURFACE_FLAG_OPAQUE
    | SURFACE_FLAG_FOCUSABLE
    | SURFACE_FLAG_REQUEST_FOCUS;
pub const SURFACE_STATE_VISIBLE: u32 = 1 << 0;
pub const SURFACE_STATE_FOCUSED: u32 = 1 << 1;
pub const SURFACE_STATE_FULLY_OCCLUDED: u32 = 1 << 2;
pub const SURFACE_ABI_VERSION: u16 = 1;
const MAX_LIVE_SURFACES: u32 = 16;
const MAX_SURFACE_IMAGE_BYTES: u64 = 64 * 1024 * 1024;
const SURFACE_VA_SLOT_BYTES: u64 = 256 * 1024 * 1024;

pub const GPU_SUBMISSION_VERSION: u16 = 1;
pub const GPU_SUBMIT_COMPUTE: u16 = 1 << 0;
pub const GPU_SUBMIT_GRAPHICS: u16 = 1 << 1;
pub const GPU_SUBMIT_PRESENT: u16 = 1 << 2;
pub const GPU_SUBMIT_VALID_FLAGS: u16 =
    GPU_SUBMIT_COMPUTE | GPU_SUBMIT_GRAPHICS | GPU_SUBMIT_PRESENT;
pub const GPU_BINDING_READ: u16 = 1 << 0;
pub const GPU_BINDING_WRITE: u16 = 1 << 1;
pub const GPU_BINDING_VALID_ACCESS: u16 = GPU_BINDING_READ | GPU_BINDING_WRITE;
pub const GPU_BINDING_BUFFER: u16 = 1;
pub const GPU_BINDING_IMAGE: u16 = 2;
pub const GPU_MAX_WORKGROUP_COUNT: u32 = 65_535;

const SOFTWARE_ADAPTER_HANDLE: EmuruHandle = EmuruHandle::new(0, TYPE_ID_GPU_ADAPTER, 1);
const SOFTWARE_OUTPUT_HANDLE: EmuruHandle =
    EmuruHandle::new(0, crate::objects::TYPE_ID_DISPLAY_OUTPUT, 1);
const VIRTIO_ADAPTER_HANDLE: EmuruHandle = EmuruHandle::new(1, TYPE_ID_GPU_ADAPTER, 1);
const VIRTIO_OUTPUT_HANDLE: EmuruHandle =
    EmuruHandle::new(1, crate::objects::TYPE_ID_DISPLAY_OUTPUT, 1);
const NATIVE_ADAPTER_HANDLE: EmuruHandle = EmuruHandle::new(2, TYPE_ID_GPU_ADAPTER, 1);
const NATIVE_OUTPUT_HANDLE: EmuruHandle =
    EmuruHandle::new(2, crate::objects::TYPE_ID_DISPLAY_OUTPUT, 1);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct GpuAdapterInfo {
    pub adapter: u64,
    pub output: u64,
    pub backend: u8,
    pub engines: u8,
    pub reserved0: u16,
    pub max_image_dimension: u32,
    pub max_buffer_bytes: u64,
    pub width: u32,
    pub height: u32,
    pub refresh_millihz: u32,
    pub format: u32,
    pub reset_generation: u64,
    pub completed_frames: u64,
}

struct GpuController {
    adapter: GpuAdapterObject,
    output: DisplayOutputObject,
    accelerated: Option<(GpuAdapterObject, DisplayOutputObject)>,
    completed_frames: u64,
}

static CONTROLLER: IrqSafeSpinlock<Option<GpuController>> = IrqSafeSpinlock::new(None);
static ADAPTER_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());
static LAST_PRESENT_TSC: AtomicU64 = AtomicU64::new(0);
static PRESENT_INTERVAL_CYCLES: AtomicU64 = AtomicU64::new(0);

#[derive(Debug, Clone, Copy)]
#[repr(C)]
pub struct GpuFrameTelemetry {
    pub version: u16,
    pub flags: u16,
    pub width: u32,
    pub height: u32,
    pub refresh_millihz: u32,
    pub reserved: u32,
    pub completed_frames: u64,
    pub last_present_tsc: u64,
    pub interval_cycles: u64,
    pub cycles_per_us: u64,
}

pub const GPU_TELEMETRY_ACCELERATED_3D: u16 = 1 << 0;

pub fn frame_telemetry() -> Option<GpuFrameTelemetry> {
    let info = adapter_info()?;
    Some(GpuFrameTelemetry {
        version: 1,
        flags: if crate::driver::virtio_gpu::presentation_stats().accelerated_3d {
            GPU_TELEMETRY_ACCELERATED_3D
        } else {
            0
        },
        width: info.width,
        height: info.height,
        refresh_millihz: info.refresh_millihz,
        reserved: 0,
        completed_frames: info.completed_frames,
        last_present_tsc: LAST_PRESENT_TSC.load(Ordering::Acquire),
        interval_cycles: PRESENT_INTERVAL_CYCLES.load(Ordering::Acquire),
        cycles_per_us: crate::scheduler::cycles_per_us(),
    })
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SurfaceCreateRequest {
    pub version: u16,
    pub flags: u16,
    pub width: u32,
    pub height: u32,
    pub image_count: u8,
    pub format: u8,
    pub reserved: [u8; 6],
    pub surface_capability: u64,
    pub image_addresses: [u64; 3],
    pub stride: u32,
    pub image_bytes: u32,
    pub x: i32,
    pub y: i32,
    pub z: i32,
    pub reserved2: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SurfaceAcquireResponse {
    pub version: u16,
    pub image_index: u8,
    pub reserved: u8,
    pub stride: u32,
    pub address: u64,
    pub bytes: u64,
    pub acquire_id: u64,
    pub completed_sequence: u64,
    pub focus_epoch: u64,
    pub visible_tiles: u32,
    pub occluded_tiles: u32,
    pub state_flags: u32,
    pub reserved2: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SurfacePresentRequest {
    pub version: u16,
    pub image_index: u8,
    pub reserved: u8,
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
    pub acquire_id: u64,
    pub sequence: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SurfaceReleaseRequest {
    pub version: u16,
    pub image_index: u8,
    pub reserved0: u8,
    pub reserved1: u32,
    pub acquire_id: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SurfaceConfigureRequest {
    pub version: u16,
    pub flags: u16,
    pub x: i32,
    pub y: i32,
    pub z: i32,
    pub reserved: u32,
    pub expected_focus_epoch: u64,
}

struct SurfaceImageRuntime {
    buffer: TypedHandle<GpuBufferObject>,
    image: TypedHandle<GpuImageObject>,
    shared: Box<SharedMemoryObject>,
    user_address: u64,
}

struct SurfaceRuntime {
    owner_pid: u64,
    address_space: TypedHandle<crate::objects::AddressSpaceObject>,
    context: TypedHandle<GpuContextObject>,
    authority: Box<AuthorityRecord>,
    stride: u32,
    bytes: u64,
    images: Vec<SurfaceImageRuntime>,
    width: u32,
    height: u32,
    format: GpuFormat,
    x: i32,
    y: i32,
    z: i32,
    visible: bool,
    opaque: bool,
    focusable: bool,
    has_frame: bool,
    pixels: Vec<u32>,
    creation_serial: u64,
    visible_tiles: u32,
    occluded_tiles: u32,
    fully_occluded: bool,
}

struct SurfaceService {
    contexts: ChunkedObjectArena<GpuContextObject>,
    buffers: ChunkedObjectArena<GpuBufferObject>,
    images: ChunkedObjectArena<GpuImageObject>,
    surfaces: ChunkedObjectArena<SurfaceObject>,
    runtime: BTreeMap<u64, SurfaceRuntime>,
    schedule_cursor: u64,
    next_creation_serial: u64,
    focused: Option<u64>,
    focus_epoch: u64,
}

impl SurfaceService {
    fn new() -> Self {
        Self {
            contexts: ChunkedObjectArena::new(MAX_LIVE_SURFACES),
            buffers: ChunkedObjectArena::new(MAX_LIVE_SURFACES * 3),
            images: ChunkedObjectArena::new(MAX_LIVE_SURFACES * 3),
            surfaces: ChunkedObjectArena::new(MAX_LIVE_SURFACES),
            runtime: BTreeMap::new(),
            schedule_cursor: 0,
            next_creation_serial: 1,
            focused: None,
            focus_epoch: 1,
        }
    }

    fn ordered_surfaces(&self) -> Vec<u64> {
        let mut order: Vec<u64> = self.runtime.keys().copied().collect();
        order.sort_by_key(|raw| {
            let surface = &self.runtime[raw];
            (surface.z, surface.creation_serial)
        });
        order
    }

    fn set_focus(&mut self, target: Option<u64>) {
        let target = target.filter(|raw| {
            self.runtime
                .get(raw)
                .is_some_and(|surface| surface.visible && surface.focusable)
        });
        if self.focused != target {
            self.focused = target;
            self.focus_epoch = self.focus_epoch.wrapping_add(1).max(1);
        }
    }

    fn focus_topmost(&mut self) {
        let target = self
            .ordered_surfaces()
            .into_iter()
            .rev()
            .find(|raw| {
                self.runtime
                    .get(raw)
                    .is_some_and(|surface| surface.visible && surface.focusable)
            });
        self.set_focus(target);
    }

    fn region_fully_covered(
        covers: &[(i32, i32, i32, i32)],
        left: i32,
        top: i32,
        right: i32,
        bottom: i32,
    ) -> bool {
        // Extend a covered horizontal prefix until no overlapping rectangle
        // can grow it. With at most 16 surfaces this is bounded, exact, and
        // avoids heap allocation in every scanline of an occlusion update.
        for row in top..bottom {
            let mut covered = left;
            loop {
                let mut extended = covered;
                for &(x, y, rect_right, rect_bottom) in covers {
                    if y <= row
                        && rect_bottom > row
                        && x <= covered
                        && rect_right > extended
                    {
                        extended = rect_right.min(right);
                    }
                }
                if extended >= right {
                    break;
                }
                if extended == covered {
                    return false;
                }
                covered = extended;
            }
        }
        true
    }

    fn recompute_occlusion(&mut self, screen_width: u32, screen_height: u32) {
        const TILE: i32 = 32;
        let order = self.ordered_surfaces();
        let mut higher: Vec<(i32, i32, i32, i32)> = Vec::new();
        for raw in order.into_iter().rev() {
            let (x, y, right, bottom, visible, opaque) = {
                let surface = &self.runtime[&raw];
                (
                    surface.x.max(0),
                    surface.y.max(0),
                    (surface.x as i64 + surface.width as i64)
                        .min(screen_width as i64)
                        .max(0) as i32,
                    (surface.y as i64 + surface.height as i64)
                        .min(screen_height as i64)
                        .max(0) as i32,
                    surface.visible && surface.has_frame,
                    surface.opaque,
                )
            };
            let surface = self.runtime.get_mut(&raw).unwrap();
            if !visible || right <= x || bottom <= y {
                surface.visible_tiles = 0;
                surface.occluded_tiles = 0;
                surface.fully_occluded = false;
                continue;
            }
            let mut total_tiles = 0u32;
            let mut occluded_tiles = 0u32;
            let mut tile_y = y / TILE;
            while tile_y * TILE < bottom {
                let mut tile_x = x / TILE;
                while tile_x * TILE < right {
                    let left = (tile_x * TILE).max(x);
                    let top = (tile_y * TILE).max(y);
                    let tile_right = ((tile_x + 1) * TILE).min(right);
                    let tile_bottom = ((tile_y + 1) * TILE).min(bottom);
                    total_tiles += 1;
                    if Self::region_fully_covered(
                        &higher,
                        left,
                        top,
                        tile_right,
                        tile_bottom,
                    ) {
                        occluded_tiles += 1;
                    }
                    tile_x += 1;
                }
                tile_y += 1;
            }
            surface.visible_tiles = total_tiles.saturating_sub(occluded_tiles);
            surface.occluded_tiles = occluded_tiles;
            surface.fully_occluded =
                Self::region_fully_covered(&higher, x, y, right, bottom);
            if opaque {
                higher.push((x, y, right, bottom));
            }
        }
    }
}

static SURFACE_SERVICE: IrqSafeSpinlock<Option<SurfaceService>> = IrqSafeSpinlock::new(None);

pub fn adapter_authority() -> &'static AuthorityRecord {
    let existing = ADAPTER_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let policy = PolicyId::new(0x454d_5552_5547_5055).unwrap();
    let candidate = Box::into_raw(Box::new(
        AuthorityRecord::new(SOFTWARE_ADAPTER_HANDLE, policy, 1).unwrap(),
    ));
    match ADAPTER_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        candidate,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*candidate },
        Err(winner) => {
            unsafe { drop(Box::from_raw(candidate)) };
            unsafe { &*winner }
        }
    }
}

pub fn register_software_display(
    width: u32,
    height: u32,
    pixel_format: u32,
) -> Result<(), &'static str> {
    let format = match pixel_format {
        0 => GpuFormat::Rgba8Srgb,
        1 => GpuFormat::Bgra8Srgb,
        _ => GpuFormat::Bgra8Unorm,
    };
    let mut controller = CONTROLLER.lock();
    if let Some(existing) = controller.as_ref() {
        if existing.output.width() == width
            && existing.output.height() == height
            && existing.adapter.backend() == GpuBackendKind::Software
        {
            return Ok(());
        }
        return Err("gpu: adapter already registered");
    }
    let maximum_buffer = (width as u64)
        .checked_mul(height as u64)
        .and_then(|pixels| pixels.checked_mul(4))
        .and_then(|frame| frame.checked_mul(3))
        .ok_or("gpu: display dimensions overflow")?;
    let adapter = GpuAdapterObject::new(
        1,
        GpuBackendKind::Software,
        GpuEngineMask::GRAPHICS | GpuEngineMask::TRANSFER | GpuEngineMask::PRESENT,
        maximum_buffer,
        core::cmp::max(width, height),
    )
    .ok_or("gpu: invalid software adapter")?;
    let output = DisplayOutputObject::new(SOFTWARE_ADAPTER_HANDLE, width, height, 60_000, format)
        .ok_or("gpu: invalid software output")?;
    *controller = Some(GpuController {
        adapter,
        output,
        accelerated: None,
        completed_frames: 0,
    });
    crate::serial_log!(
        "gpu: software adapter registered output={}x{} format={:?}",
        width,
        height,
        format
    );
    Ok(())
}

pub fn register_virtio_display(
    width: u32,
    height: u32,
    accelerated_3d: bool,
) -> Result<(), &'static str> {
    let mut controller = CONTROLLER.lock();
    let controller = controller
        .as_mut()
        .ok_or("gpu: software recovery adapter is not registered")?;
    if let Some((adapter, output)) = controller.accelerated.as_ref() {
        // A primary native renderer outranks the secondary VirtIO scanout. The
        // latter remains active as an IOMMU-isolated presentation mirror.
        if adapter.backend() == GpuBackendKind::Native
            && output.width() == width
            && output.height() == height
        {
            return Ok(());
        }
        return Err("gpu: accelerated adapter already registered");
    }
    let engines = GpuEngineMask::TRANSFER
        | GpuEngineMask::PRESENT
        | if accelerated_3d {
            GpuEngineMask::GRAPHICS
        } else {
            GpuEngineMask::NONE
        };
    let adapter = GpuAdapterObject::new(
        2,
        GpuBackendKind::Virtio,
        engines,
        256 * 1024 * 1024,
        core::cmp::max(width, height),
    )
    .ok_or("gpu: invalid virtio adapter")?;
    let output = DisplayOutputObject::new(
        VIRTIO_ADAPTER_HANDLE,
        width,
        height,
        60_000,
        GpuFormat::Bgra8Srgb,
    )
    .ok_or("gpu: invalid virtio output")?;
    controller.accelerated = Some((adapter, output));
    Ok(())
}

pub fn register_native_display(
    width: u32,
    height: u32,
    video_memory_bytes: u64,
) -> Result<(), &'static str> {
    let mut controller = CONTROLLER.lock();
    let controller = controller
        .as_mut()
        .ok_or("gpu: software recovery adapter is not registered")?;
    if controller.accelerated.is_some() {
        return Err("gpu: accelerated adapter already registered");
    }
    let adapter = GpuAdapterObject::new(
        3,
        GpuBackendKind::Native,
        GpuEngineMask::GRAPHICS | GpuEngineMask::TRANSFER | GpuEngineMask::PRESENT,
        video_memory_bytes,
        core::cmp::max(width, height),
    )
    .ok_or("gpu: invalid native adapter")?;
    let output = DisplayOutputObject::new(
        NATIVE_ADAPTER_HANDLE,
        width,
        height,
        60_000,
        GpuFormat::Bgra8Srgb,
    )
    .ok_or("gpu: invalid native output")?;
    controller.accelerated = Some((adapter, output));
    crate::serial_log!("gpu: native accelerated adapter cataloged");
    Ok(())
}

pub fn accelerated_adapter_info() -> Option<GpuAdapterInfo> {
    let controller = CONTROLLER.lock();
    let (adapter, output) = controller.as_ref()?.accelerated.as_ref()?;
    let (adapter_handle, output_handle) = match adapter.backend() {
        GpuBackendKind::Native => (NATIVE_ADAPTER_HANDLE, NATIVE_OUTPUT_HANDLE),
        _ => (VIRTIO_ADAPTER_HANDLE, VIRTIO_OUTPUT_HANDLE),
    };
    Some(GpuAdapterInfo {
        adapter: adapter_handle.as_u64(),
        output: output_handle.as_u64(),
        backend: adapter.backend() as u8,
        engines: adapter.engines().bits(),
        reserved0: 0,
        max_image_dimension: adapter.max_image_dimension(),
        max_buffer_bytes: adapter.max_buffer_bytes(),
        width: output.width(),
        height: output.height(),
        refresh_millihz: output.refresh_millihz(),
        format: output.format() as u32,
        reset_generation: adapter.reset_generation(),
        completed_frames: 0,
    })
}

pub fn adapter_info() -> Option<GpuAdapterInfo> {
    let controller = CONTROLLER.lock();
    let controller = controller.as_ref()?;
    Some(GpuAdapterInfo {
        adapter: SOFTWARE_ADAPTER_HANDLE.as_u64(),
        output: SOFTWARE_OUTPUT_HANDLE.as_u64(),
        backend: controller.adapter.backend() as u8,
        engines: controller.adapter.engines().bits(),
        reserved0: 0,
        max_image_dimension: controller.adapter.max_image_dimension(),
        max_buffer_bytes: controller.adapter.max_buffer_bytes(),
        width: controller.output.width(),
        height: controller.output.height(),
        refresh_millihz: controller.output.refresh_millihz(),
        format: controller.output.format() as u32,
        reset_generation: controller.adapter.reset_generation(),
        completed_frames: controller.completed_frames,
    })
}

pub fn note_software_submission() {
    if let Some(controller) = CONTROLLER.lock().as_mut() {
        controller.completed_frames = controller.completed_frames.saturating_add(1);
    }
    let now = crate::scheduler::executor::read_tsc();
    let previous = LAST_PRESENT_TSC.swap(now, Ordering::AcqRel);
    if previous != 0 {
        let interval = now.saturating_sub(previous);
        let smoothed = match PRESENT_INTERVAL_CYCLES.load(Ordering::Acquire) {
            0 => interval,
            old => old.saturating_mul(7).saturating_add(interval) / 8,
        };
        PRESENT_INTERVAL_CYCLES.store(smoothed, Ordering::Release);
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct GpuBinding {
    pub capability: u64,
    pub offset: u64,
    pub length: u64,
    pub slot: u16,
    pub access: u16,
    pub kind: u16,
    pub reserved: u16,
}

impl GpuBinding {
    pub const ZERO: Self = Self {
        capability: 0,
        offset: 0,
        length: 0,
        slot: 0,
        access: 0,
        kind: 0,
        reserved: 0,
    };

    const fn is_zero(self) -> bool {
        self.capability == 0
            && self.offset == 0
            && self.length == 0
            && self.slot == 0
            && self.access == 0
            && self.kind == 0
            && self.reserved == 0
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct GpuTimelinePoint {
    pub capability: u64,
    pub value: u64,
}

impl GpuTimelinePoint {
    pub const ZERO: Self = Self {
        capability: 0,
        value: 0,
    };

    const fn is_zero(self) -> bool {
        self.capability == 0 && self.value == 0
    }
}

/// Fixed-layout syscall payload. All limits are encoded in the immutable plan;
/// the caller still supplies every binding, range, dependency, and workload.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct GpuSubmissionDescriptor {
    pub version: u16,
    pub flags: u16,
    pub binding_count: u16,
    pub wait_count: u8,
    pub signal_count: u8,
    pub plan_capability: u64,
    pub sequence: u64,
    pub workgroup_x: u32,
    pub workgroup_y: u32,
    pub workgroup_z: u32,
    pub reserved: u32,
    pub bindings: [GpuBinding; crate::objects::gpu::MAX_GPU_BINDINGS as usize],
    pub waits: [GpuTimelinePoint; crate::objects::gpu::MAX_GPU_TIMELINE_WAITS as usize],
    pub signals: [GpuTimelinePoint; crate::objects::gpu::MAX_GPU_TIMELINE_SIGNALS as usize],
}

impl GpuSubmissionDescriptor {
    pub const fn empty() -> Self {
        Self {
            version: GPU_SUBMISSION_VERSION,
            flags: 0,
            binding_count: 0,
            wait_count: 0,
            signal_count: 0,
            plan_capability: 0,
            sequence: 0,
            workgroup_x: 0,
            workgroup_y: 0,
            workgroup_z: 0,
            reserved: 0,
            bindings: [GpuBinding::ZERO; crate::objects::gpu::MAX_GPU_BINDINGS as usize],
            waits: [GpuTimelinePoint::ZERO; crate::objects::gpu::MAX_GPU_TIMELINE_WAITS as usize],
            signals: [GpuTimelinePoint::ZERO;
                crate::objects::gpu::MAX_GPU_TIMELINE_SIGNALS as usize],
        }
    }
}

const _: () = assert!(core::mem::size_of::<GpuBinding>() == 32);
const _: () = assert!(core::mem::size_of::<GpuTimelinePoint>() == 16);
const _: () = assert!(core::mem::size_of::<GpuSubmissionDescriptor>() == 1320);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GpuSubmissionError {
    WrongVersion,
    InvalidFlags,
    InvalidCount,
    InvalidPlan,
    InvalidSequence,
    InvalidWorkload,
    InvalidBinding,
    InvalidTimeline,
    NonCanonical,
}

/// Performs all descriptor-only checks before any backend or queue state is
/// touched. Capability type, generation, rights, and context checks follow in
/// the broker using the authenticated process capability space.
pub fn validate_submission_descriptor(
    descriptor: &GpuSubmissionDescriptor,
) -> Result<(), GpuSubmissionError> {
    if descriptor.version != GPU_SUBMISSION_VERSION {
        return Err(GpuSubmissionError::WrongVersion);
    }
    if descriptor.flags == 0
        || descriptor.flags & !GPU_SUBMIT_VALID_FLAGS != 0
        || descriptor.flags.count_ones() != 1
    {
        return Err(GpuSubmissionError::InvalidFlags);
    }
    let binding_count = descriptor.binding_count as usize;
    let wait_count = descriptor.wait_count as usize;
    let signal_count = descriptor.signal_count as usize;
    if binding_count == 0
        || binding_count > descriptor.bindings.len()
        || wait_count > descriptor.waits.len()
        || signal_count > descriptor.signals.len()
    {
        return Err(GpuSubmissionError::InvalidCount);
    }
    if crate::objects::CapabilityToken::from_raw(descriptor.plan_capability).is_none() {
        return Err(GpuSubmissionError::InvalidPlan);
    }
    if descriptor.sequence == 0 {
        return Err(GpuSubmissionError::InvalidSequence);
    }
    if descriptor.reserved != 0
        || descriptor.workgroup_x == 0
        || descriptor.workgroup_y == 0
        || descriptor.workgroup_z == 0
        || descriptor.workgroup_x > GPU_MAX_WORKGROUP_COUNT
        || descriptor.workgroup_y > GPU_MAX_WORKGROUP_COUNT
        || descriptor.workgroup_z > GPU_MAX_WORKGROUP_COUNT
    {
        return Err(GpuSubmissionError::InvalidWorkload);
    }
    for (index, binding) in descriptor.bindings.iter().copied().enumerate() {
        if index >= binding_count {
            if !binding.is_zero() {
                return Err(GpuSubmissionError::NonCanonical);
            }
            continue;
        }
        if crate::objects::CapabilityToken::from_raw(binding.capability).is_none()
            || binding.length == 0
            || binding.offset.checked_add(binding.length).is_none()
            || binding.access == 0
            || binding.access & !GPU_BINDING_VALID_ACCESS != 0
            || !matches!(binding.kind, GPU_BINDING_BUFFER | GPU_BINDING_IMAGE)
            || binding.reserved != 0
        {
            return Err(GpuSubmissionError::InvalidBinding);
        }
        if descriptor.bindings[..index]
            .iter()
            .any(|other| other.slot == binding.slot)
        {
            return Err(GpuSubmissionError::InvalidBinding);
        }
    }
    for (index, point) in descriptor.waits.iter().copied().enumerate() {
        if index >= wait_count {
            if !point.is_zero() {
                return Err(GpuSubmissionError::NonCanonical);
            }
        } else if crate::objects::CapabilityToken::from_raw(point.capability).is_none() {
            return Err(GpuSubmissionError::InvalidTimeline);
        }
    }
    for (index, point) in descriptor.signals.iter().copied().enumerate() {
        if index >= signal_count {
            if !point.is_zero() {
                return Err(GpuSubmissionError::NonCanonical);
            }
        } else if point.value == 0
            || crate::objects::CapabilityToken::from_raw(point.capability).is_none()
            || descriptor.signals[..index]
                .iter()
                .any(|other| other.capability == point.capability)
        {
            return Err(GpuSubmissionError::InvalidTimeline);
        }
    }
    Ok(())
}

pub unsafe fn create_surface(
    process: TypedHandle<crate::objects::ProcessObject>,
    address_space: TypedHandle<crate::objects::AddressSpaceObject>,
    owner: PrincipalId,
    pid: u64,
    can_manage_focus: bool,
    request: &mut SurfaceCreateRequest,
) -> Result<CapabilityToken, &'static str> {
    let display = crate::display::info().ok_or("surface: display unavailable")?;
    let format = match request.format {
        value if value == GpuFormat::Bgra8Srgb as u8 => GpuFormat::Bgra8Srgb,
        value if value == GpuFormat::Rgba8Srgb as u8 => GpuFormat::Rgba8Srgb,
        value if value == GpuFormat::Bgra8Unorm as u8 => GpuFormat::Bgra8Unorm,
        value if value == GpuFormat::Rgba8Unorm as u8 => GpuFormat::Rgba8Unorm,
        _ => return Err("surface: unsupported format"),
    };
    if request.version != SURFACE_ABI_VERSION
        || request.flags & !SURFACE_VALID_FLAGS != 0
        || request.flags & SURFACE_FLAG_OPAQUE == 0
        || request.flags & SURFACE_FLAG_REQUEST_FOCUS != 0
            && (request.flags & SURFACE_FLAG_FOCUSABLE == 0 || !can_manage_focus)
        || request.reserved != [0; 6]
        || request.reserved2 != 0
        || !(2..=3).contains(&request.image_count)
        || request.width == 0
        || request.height == 0
        || request.width > display.width
        || request.height > display.height
        || request.surface_capability != 0
        || request.image_addresses != [0; 3]
        || request.stride != 0
        || request.image_bytes != 0
        || !(-1024..=1024).contains(&request.z)
        || request.x as i64 + request.width as i64 <= 0
        || request.y as i64 + request.height as i64 <= 0
        || request.x >= display.width as i32
        || request.y >= display.height as i32
    {
        return Err("surface: noncanonical create request");
    }
    let stride = request.width.checked_mul(4).ok_or("surface: stride overflow")?;
    let used_bytes = (stride as u64)
        .checked_mul(request.height as u64)
        .ok_or("surface: size overflow")?;
    let bytes = used_bytes
        .checked_add(4095)
        .map(|value| value & !4095)
        .filter(|value| *value != 0 && *value <= MAX_SURFACE_IMAGE_BYTES)
        .ok_or("surface: image exceeds fixed budget")?;
    let pixel_count = (request.width as usize)
        .checked_mul(request.height as usize)
        .ok_or("surface: composition cache overflow")?;
    let mut pixels = Vec::new();
    pixels
        .try_reserve_exact(pixel_count)
        .map_err(|_| "surface: composition cache allocation failed")?;
    pixels.resize(pixel_count, 0);

    let mut service_guard = SURFACE_SERVICE.lock();
    if service_guard.is_none() {
        *service_guard = Some(SurfaceService::new());
    }
    let service = service_guard.as_mut().unwrap();
    if service.runtime.len() >= MAX_LIVE_SURFACES as usize {
        return Err("surface: global surface budget exhausted");
    }
    let context_object = GpuContextObject::new(
        SOFTWARE_ADAPTER_HANDLE,
        owner,
        bytes * request.image_count as u64,
        1,
    )
    .ok_or("surface: invalid context")?;
    let context = service
        .contexts
        .allocate(context_object)
        .ok_or("surface: context arena exhausted")?;
    let mut runtime_images: Vec<SurfaceImageRuntime> = Vec::new();
    let mut image_handles: Vec<EmuruHandle> = Vec::new();
    for _ in 0..request.image_count {
        let buffer_object = GpuBufferObject::new(
            context.as_raw(),
            bytes,
            4096,
            GpuBufferUsage::IMAGE | GpuBufferUsage::SCANOUT,
            GpuMemoryDomain::System,
        )
        .ok_or("surface: invalid buffer")?;
        let Some(buffer) = service.buffers.allocate(buffer_object) else {
            for image in runtime_images.drain(..) {
                let _ = service.images.free(image.image);
                let _ = service.buffers.free(image.buffer);
            }
            let _ = service.contexts.free(context);
            return Err("surface: buffer arena exhausted");
        };
        let image_object = GpuImageObject::new(
            context.as_raw(),
            buffer.as_raw(),
            bytes,
            request.width,
            request.height,
            stride,
            format,
        )
        .ok_or("surface: invalid image")?;
        let Some(image) = service.images.allocate(image_object) else {
            let _ = service.buffers.free(buffer);
            for prior in runtime_images.drain(..) {
                let _ = service.images.free(prior.image);
                let _ = service.buffers.free(prior.buffer);
            }
            let _ = service.contexts.free(context);
            return Err("surface: image arena exhausted");
        };
        let shared = match SharedMemoryObject::allocate(
            owner,
            bytes,
            MemoryFlags::READ | MemoryFlags::WRITE | MemoryFlags::SHARED,
            MemoryResidency::Pinned,
        ) {
            Ok(shared) => Box::new(shared),
            Err(error) => {
                let _ = service.images.free(image);
                let _ = service.buffers.free(buffer);
                for prior in runtime_images.drain(..) {
                    let _ = service.images.free(prior.image);
                    let _ = service.buffers.free(prior.buffer);
                }
                let _ = service.contexts.free(context);
                return Err(error);
            }
        };
        image_handles.push(image.as_raw());
        runtime_images.push(SurfaceImageRuntime {
            buffer,
            image,
            shared,
            user_address: 0,
        });
    }
    let surface_object = SurfaceObject::new(
        owner,
        request.width,
        request.height,
        format,
        &image_handles,
    )
    .ok_or("surface: invalid object")?;
    let Some(surface) = service.surfaces.allocate(surface_object) else {
        for image in runtime_images.drain(..) {
            let _ = service.images.free(image.image);
            let _ = service.buffers.free(image.buffer);
        }
        let _ = service.contexts.free(context);
        return Err("surface: surface arena exhausted");
    };
    let slot_end = crate::objects::USER_ADDRESS_BASE + crate::objects::USER_ADDRESS_SIZE
        - surface.index() as u64 * SURFACE_VA_SLOT_BYTES;
    let base = slot_end - SURFACE_VA_SLOT_BYTES;
    let mut mapped = 0usize;
    for (index, image) in runtime_images.iter_mut().enumerate() {
        let address = base + index as u64 * MAX_SURFACE_IMAGE_BYTES;
        let shared: &'static SharedMemoryObject = &*(image.shared.as_ref() as *const _);
        let result = crate::process::with_address_space_mut(address_space, |space| {
            space.map_shared_memory(shared, address, true)
        });
        if !matches!(result, Some(Ok(()))) {
            for prior in runtime_images.iter().take(mapped) {
                let _ = crate::process::with_address_space_mut(address_space, |space| {
                    space.unmap_shared_memory(prior.user_address)
                });
            }
            let _ = service.surfaces.free(surface);
            for image in runtime_images.drain(..) {
                let _ = service.images.free(image.image);
                let _ = service.buffers.free(image.buffer);
            }
            let _ = service.contexts.free(context);
            return Err("surface: image mapping failed");
        }
        image.user_address = address;
        mapped += 1;
    }
    let policy = PolicyId::new(0x5355_5246_0000_0001 ^ surface.as_u64()).unwrap();
    let authority = Box::new(
        AuthorityRecord::new(surface.as_raw(), policy, 1).unwrap(),
    );
    let authority_ref: &'static AuthorityRecord = &*(authority.as_ref() as *const _);
    let creation_serial = service.next_creation_serial;
    service.next_creation_serial = service.next_creation_serial.wrapping_add(1).max(1);
    service.runtime.insert(
        surface.as_u64(),
        SurfaceRuntime {
            owner_pid: pid,
            address_space,
            context,
            authority,
            stride,
            bytes,
            images: runtime_images,
            width: request.width,
            height: request.height,
            format,
            x: request.x,
            y: request.y,
            z: request.z,
            visible: request.flags & SURFACE_FLAG_VISIBLE != 0,
            opaque: true,
            focusable: request.flags & SURFACE_FLAG_FOCUSABLE != 0,
            has_frame: false,
            pixels,
            creation_serial,
            visible_tiles: 0,
            occluded_tiles: 0,
            fully_occluded: false,
        },
    );
    if request.flags & SURFACE_FLAG_REQUEST_FOCUS != 0 {
        service.set_focus(Some(surface.as_u64()));
    }
    service.recompute_occlusion(display.width, display.height);
    drop(service_guard);

    let capability = match crate::process::issue_object_capability(
        process,
        Rights::from_bits(
            SURFACE_RIGHTS
                | if can_manage_focus {
                    SURFACE_RIGHT_FOCUS_ADMIN
                } else {
                    0
                },
        ),
        authority_ref,
    ) {
        Ok(capability) => capability,
        Err(error) => {
            close_surface(surface.as_raw(), pid);
            return Err(error);
        }
    };
    request.surface_capability = capability.raw();
    request.stride = stride;
    request.image_bytes = bytes as u32;
    let service_guard = SURFACE_SERVICE.lock();
    let runtime = service_guard
        .as_ref()
        .and_then(|service| service.runtime.get(&surface.as_u64()))
        .ok_or("surface: runtime disappeared")?;
    for (destination, image) in request.image_addresses.iter_mut().zip(runtime.images.iter()) {
        *destination = image.user_address;
    }
    Ok(capability)
}

pub fn acquire_surface_image(
    handle: EmuruHandle,
    pid: u64,
) -> Result<SurfaceAcquireResponse, &'static str> {
    let service = SURFACE_SERVICE.lock();
    let service = service.as_ref().ok_or("surface: service unavailable")?;
    let runtime = service
        .runtime
        .get(&handle.as_u64())
        .filter(|runtime| runtime.owner_pid == pid)
        .ok_or("surface: ownership mismatch")?;
    let surface = service
        .surfaces
        .get(TypedHandle::from_raw_handle(handle))
        .ok_or("surface: stale handle")?;
    let lease = surface.acquire_image().map_err(|_| "surface: no free image")?;
    let image = runtime
        .images
        .get(lease.index as usize)
        .ok_or("surface: corrupt image index")?;
    Ok(SurfaceAcquireResponse {
        version: SURFACE_ABI_VERSION,
        image_index: lease.index,
        reserved: 0,
        stride: runtime.stride,
        address: image.user_address,
        bytes: runtime.bytes,
        acquire_id: lease.acquire_id,
        completed_sequence: surface.completed(),
        focus_epoch: service.focus_epoch,
        visible_tiles: runtime.visible_tiles,
        occluded_tiles: runtime.occluded_tiles,
        state_flags: (if runtime.visible { SURFACE_STATE_VISIBLE } else { 0 })
            | (if service.focused == Some(handle.as_u64()) {
                SURFACE_STATE_FOCUSED
            } else {
                0
            })
            | (if runtime.fully_occluded {
                SURFACE_STATE_FULLY_OCCLUDED
            } else {
                0
            }),
        reserved2: 0,
    })
}

pub fn submit_surface(
    handle: EmuruHandle,
    pid: u64,
    request: SurfacePresentRequest,
) -> Result<(), &'static str> {
    if request.version != SURFACE_ABI_VERSION || request.reserved != 0 || request.sequence == 0 {
        return Err("surface: noncanonical present request");
    }
    {
        let service_guard = SURFACE_SERVICE.lock();
        let service = service_guard
            .as_ref()
            .ok_or("surface: service unavailable")?;
        let runtime = service
            .runtime
            .get(&handle.as_u64())
            .filter(|runtime| runtime.owner_pid == pid)
            .ok_or("surface: ownership mismatch")?;
        let image = runtime
            .images
            .get(request.image_index as usize)
            .ok_or("surface: invalid image")?;
        let surface = service
            .surfaces
            .get(TypedHandle::from_raw_handle(handle))
            .ok_or("surface: stale handle")?;
        surface
            .queue_present(
                SurfaceImageLease {
                    index: request.image_index,
                    image: image.image.as_raw(),
                    acquire_id: request.acquire_id,
                },
                request.sequence,
                SurfaceDamage {
                    x: request.x,
                    y: request.y,
                    width: request.width,
                    height: request.height,
                },
            )
            .map_err(|_| "surface: present rejected")?;
    }
    crate::display::wake_deferred_presenter();
    if crate::display::deferred_presenter_cpu().is_none() {
        let _ = process_one_surface();
    }
    Ok(())
}

pub fn release_surface_image(
    handle: EmuruHandle,
    pid: u64,
    request: SurfaceReleaseRequest,
) -> Result<(), &'static str> {
    if request.version != SURFACE_ABI_VERSION
        || request.reserved0 != 0
        || request.reserved1 != 0
    {
        return Err("surface: noncanonical release request");
    }
    let service = SURFACE_SERVICE.lock();
    let service = service.as_ref().ok_or("surface: service unavailable")?;
    let runtime = service
        .runtime
        .get(&handle.as_u64())
        .filter(|runtime| runtime.owner_pid == pid)
        .ok_or("surface: ownership mismatch")?;
    let image = runtime
        .images
        .get(request.image_index as usize)
        .ok_or("surface: invalid image")?;
    service
        .surfaces
        .get(TypedHandle::from_raw_handle(handle))
        .ok_or("surface: stale handle")?
        .release_image(SurfaceImageLease {
            index: request.image_index,
            image: image.image.as_raw(),
            acquire_id: request.acquire_id,
        })
        .map_err(|_| "surface: release rejected")
}

pub fn configure_surface(
    handle: EmuruHandle,
    pid: u64,
    can_manage_focus: bool,
    request: SurfaceConfigureRequest,
) -> Result<u64, &'static str> {
    const CONFIGURE_FLAGS: u16 = SURFACE_FLAG_VISIBLE | SURFACE_FLAG_REQUEST_FOCUS;
    let display = crate::display::info().ok_or("surface: display unavailable")?;
    if request.version != SURFACE_ABI_VERSION
        || request.flags & !CONFIGURE_FLAGS != 0
        || request.reserved != 0
        || !(-1024..=1024).contains(&request.z)
        || request.expected_focus_epoch == 0
    {
        return Err("surface: noncanonical configure request");
    }
    let (old_x, old_y, old_width, old_height, new_x, new_y, focus_epoch) = {
        let mut service_guard = SURFACE_SERVICE.lock();
        let service = service_guard
            .as_mut()
            .ok_or("surface: service unavailable")?;
        if request.expected_focus_epoch != service.focus_epoch {
            return Err("surface: stale focus epoch");
        }
        let runtime = service
            .runtime
            .get_mut(&handle.as_u64())
            .filter(|runtime| runtime.owner_pid == pid)
            .ok_or("surface: ownership mismatch")?;
        if request.x as i64 + runtime.width as i64 <= 0
            || request.y as i64 + runtime.height as i64 <= 0
            || request.x >= display.width as i32
            || request.y >= display.height as i32
            || request.flags & SURFACE_FLAG_REQUEST_FOCUS != 0
                && (!runtime.focusable || !can_manage_focus)
        {
            return Err("surface: configure policy denied");
        }
        let old = (runtime.x, runtime.y, runtime.width, runtime.height);
        runtime.x = request.x;
        runtime.y = request.y;
        runtime.z = request.z;
        runtime.visible = request.flags & SURFACE_FLAG_VISIBLE != 0;
        let new = (runtime.x, runtime.y);
        if request.flags & SURFACE_FLAG_REQUEST_FOCUS != 0 {
            service.set_focus(Some(handle.as_u64()));
        } else if service.focused == Some(handle.as_u64()) && !runtime.visible {
            service.focus_topmost();
        }
        service.recompute_occlusion(display.width, display.height);
        (old.0, old.1, old.2, old.3, new.0, new.1, service.focus_epoch)
    };
    let left = old_x.min(new_x);
    let top = old_y.min(new_y);
    let right = (old_x as i64 + old_width as i64)
        .max(new_x as i64 + old_width as i64);
    let bottom = (old_y as i64 + old_height as i64)
        .max(new_y as i64 + old_height as i64);
    let _ = crate::display::recompose_scene(
        left,
        top,
        (right - left as i64).min(u32::MAX as i64) as u32,
        (bottom - top as i64).min(u32::MAX as i64) as u32,
    );
    Ok(focus_epoch)
}

pub fn close_surface(handle: EmuruHandle, pid: u64) {
    if handle.type_id() != TYPE_ID_SURFACE {
        return;
    }
    // Scan-out holds the display lock before entering the compositor, so
    // snapshot immutable geometry before taking the compositor lock here.
    let display = crate::display::info();
    let mut service_guard = SURFACE_SERVICE.lock();
    let Some(service) = service_guard.as_mut() else { return };
    let Some(runtime) = service.runtime.remove(&handle.as_u64()) else { return };
    if runtime.owner_pid != pid {
        service.runtime.insert(handle.as_u64(), runtime);
        return;
    }
    let _ = runtime.authority.revoke_all();
    for image in &runtime.images {
        let _ = crate::process::with_address_space_mut(runtime.address_space, |space| unsafe {
            space.unmap_shared_memory(image.user_address)
        });
    }
    let _ = service
        .surfaces
        .free(TypedHandle::from_raw_handle(handle));
    for image in &runtime.images {
        let _ = service.images.free(image.image);
        let _ = service.buffers.free(image.buffer);
    }
    let _ = service.contexts.free(runtime.context);
    if service.focused == Some(handle.as_u64()) {
        service.focus_topmost();
    }
    if let Some(display) = display {
        service.recompute_occlusion(display.width, display.height);
    }
    let old_bounds = (runtime.x, runtime.y, runtime.width, runtime.height);
    drop(runtime);
    drop(service_guard);
    let _ = crate::display::recompose_scene(old_bounds.0, old_bounds.1, old_bounds.2, old_bounds.3);
}

/// Tears down every compositor surface owned by a process.  Capability close
/// is the normal fast path, but process termination is the final ownership
/// boundary: a faulting application must never leave a focused input target,
/// mapped image, or stale scan-out layer behind.
pub fn close_surfaces_for_pid(pid: u64) {
    let handles: Vec<EmuruHandle> = SURFACE_SERVICE
        .lock()
        .as_ref()
        .map(|service| {
            service
                .runtime
                .iter()
                .filter_map(|(raw, runtime)| {
                    (runtime.owner_pid == pid).then(|| {
                        TypedHandle::<SurfaceObject>::from_u64(*raw).as_raw()
                    })
                })
                .collect()
        })
        .unwrap_or_default();
    for handle in handles {
        close_surface(handle, pid);
    }
}

pub fn run_surface_worker_once(cpu: usize) -> bool {
    if crate::display::deferred_presenter_cpu() != Some(cpu) {
        return false;
    }
    process_one_surface()
}

fn process_one_surface() -> bool {
    // Maintain the global display -> compositor lock order on every CPU.
    let display = crate::display::info();
    let mut service_guard = SURFACE_SERVICE.lock();
    let Some(service) = service_guard.as_mut() else { return false };
    let pending = |raw: &u64| {
        service
            .surfaces
            .get(TypedHandle::from_u64(*raw))
            .is_some_and(|surface| surface.submitted() > surface.completed())
    };
    let next = service
        .runtime
        .range((core::ops::Bound::Excluded(service.schedule_cursor), core::ops::Bound::Unbounded))
        .map(|(raw, _)| *raw)
        .find(pending)
        .or_else(|| service.runtime.keys().copied().find(pending));
    let Some(raw) = next else { return false };
    service.schedule_cursor = raw;
    let surface = service.surfaces.get(TypedHandle::from_u64(raw)).unwrap();
    let Ok((index, image_handle, sequence, damage)) = surface.begin_next_present() else {
        return false;
    };
    let mut first_frame = false;
    let result = (|| -> Result<(), &'static str> {
        let runtime = service.runtime.get_mut(&raw).unwrap();
        let image = runtime
            .images
            .iter()
            .find(|image| image.image.as_u64() == image_handle.as_u64())
            .ok_or("surface: backing image missing")?;
        for row in damage.y..damage.y + damage.height {
            let start = row as usize * runtime.width as usize + damage.x as usize;
            let pixels = &mut runtime.pixels[start..start + damage.width as usize];
            let bytes = unsafe {
                core::slice::from_raw_parts_mut(pixels.as_mut_ptr() as *mut u8, pixels.len() * 4)
            };
            image.shared.read_at(
                row as u64 * runtime.stride as u64 + damage.x as u64 * 4,
                bytes,
            )?;
            if matches!(runtime.format, GpuFormat::Rgba8Srgb | GpuFormat::Rgba8Unorm) {
                for pixel in pixels {
                    *pixel = (*pixel & 0x0000_ff00)
                        | ((*pixel & 0x00ff_0000) >> 16)
                        | ((*pixel & 0x0000_00ff) << 16);
                }
            }
        }
        first_frame = !runtime.has_frame;
        runtime.has_frame = true;
        Ok(())
    })();
    let _ = surface.complete_present(index, sequence);
    // Placement and z-order did not change. Recompute only when this surface
    // joins the visible scene, rather than allocating coverage data per frame.
    if first_frame {
        if let Some(display) = display {
            service.recompute_occlusion(display.width, display.height);
        }
    }
    let runtime = service.runtime.get(&raw).unwrap();
    let translated = (
        runtime.x.saturating_add(damage.x as i32),
        runtime.y.saturating_add(damage.y as i32),
        damage.width,
        damage.height,
        runtime.visible && !runtime.fully_occluded,
    );
    drop(service_guard);
    if let Err(error) = result {
        crate::serial_log!("surface: compositor rejected frame: {}", error);
    } else if translated.4 {
        let _ = crate::display::recompose_scene(translated.0, translated.1, translated.2, translated.3);
    }
    true
}

pub fn has_visible_surfaces() -> bool {
    SURFACE_SERVICE
        .lock()
        .as_ref()
        .is_some_and(|service| {
            service.runtime.values().any(|surface| surface.visible && surface.has_frame)
        })
}

pub fn composite_scene_region(
    scanout: &mut [u32],
    screen_width: usize,
    screen_height: usize,
    damage_x: usize,
    damage_y: usize,
    damage_width: usize,
    damage_height: usize,
) {
    let service_guard = SURFACE_SERVICE.lock();
    let Some(service) = service_guard.as_ref() else { return };
    for raw in service.ordered_surfaces() {
        let surface = &service.runtime[&raw];
        if !surface.visible || !surface.has_frame {
            continue;
        }
        let left = (surface.x as i64)
            .max(damage_x as i64)
            .max(0) as usize;
        let top = (surface.y as i64)
            .max(damage_y as i64)
            .max(0) as usize;
        let right = (surface.x as i64 + surface.width as i64)
            .min((damage_x + damage_width) as i64)
            .min(screen_width as i64)
            .max(0) as usize;
        let bottom = (surface.y as i64 + surface.height as i64)
            .min((damage_y + damage_height) as i64)
            .min(screen_height as i64)
            .max(0) as usize;
        if right <= left || bottom <= top {
            continue;
        }
        let source_x = (left as i64 - surface.x as i64) as usize;
        let source_y = (top as i64 - surface.y as i64) as usize;
        for row in 0..bottom - top {
            let source = (source_y + row) * surface.width as usize + source_x;
            let destination = (top + row) * screen_width + left;
            scanout[destination..destination + right - left]
                .copy_from_slice(&surface.pixels[source..source + right - left]);
        }
    }
}

pub fn surface_work_pending(cpu: usize) -> bool {
    if crate::display::deferred_presenter_cpu() != Some(cpu) {
        return false;
    }
    SURFACE_SERVICE
        .lock()
        .as_ref()
        .is_some_and(|service| {
            service.runtime.keys().any(|raw| {
                service
                    .surfaces
                    .get(TypedHandle::from_u64(*raw))
                    .is_some_and(|surface| surface.submitted() > surface.completed())
            })
        })
}

/// Boot-time tests cover object typing, budget enforcement, queue backpressure,
/// monotonic timelines, surface ownership, and hostile descriptors.
pub fn run_self_tests() {
    let info = adapter_info().expect("gpu test: software adapter missing");
    assert_eq!(info.backend, GpuBackendKind::Software as u8);
    assert!(info.engines & GpuEngineMask::PRESENT.bits() != 0);
    // The automated machine advertises the modern VirtIO-GPU PCI identity. If
    // that function exists, a failed probe/resource setup is a test failure,
    // not an excuse to silently exercise only the software fallback.
    if crate::driver::pci::find_vendor_device(0x1af4, 0x1050).is_some() {
        assert!(crate::driver::virtio_gpu::display_info().is_some());
        let accelerated =
            accelerated_adapter_info().expect("gpu test: accelerated adapter was not cataloged");
        assert_eq!(
            accelerated.backend,
            if crate::driver::svga::ready() {
                GpuBackendKind::Native as u8
            } else {
                GpuBackendKind::Virtio as u8
            }
        );
        assert!(crate::driver::virtio_gpu::negotiated());
        let presentation = crate::driver::virtio_gpu::presentation_stats();
        assert!(presentation.ready);
        assert!(!presentation.faulted);
        if crate::driver::iommu::available() {
            assert!(presentation.iommu_isolated);
            assert!(crate::driver::virtio_iommu::operation_counts().0 >= 4);
        }
    }

    let owner = PrincipalId::new(0x4750_5554_4553_5401).unwrap();
    let adapter = EmuruHandle::new(1, TYPE_ID_GPU_ADAPTER, 7);
    let context_handle = EmuruHandle::new(2, TYPE_ID_GPU_CONTEXT, 3);
    let buffer_handle = EmuruHandle::new(3, TYPE_ID_GPU_BUFFER, 4);
    let image_a = EmuruHandle::new(4, TYPE_ID_GPU_IMAGE, 5);
    let image_b = EmuruHandle::new(5, TYPE_ID_GPU_IMAGE, 5);
    let queue_handle = EmuruHandle::new(6, TYPE_ID_GPU_QUEUE, 2);
    let pipeline_handle = EmuruHandle::new(7, TYPE_ID_GPU_PIPELINE, 2);

    let context = GpuContextObject::new(adapter, owner, 8192, 1).unwrap();
    assert!(context.reserve(4096));
    assert!(!context.reserve(8192));
    context.release(4096);

    let buffer = GpuBufferObject::new(
        context_handle,
        8192,
        4096,
        GpuBufferUsage::STORAGE | GpuBufferUsage::IMAGE,
        GpuMemoryDomain::System,
    )
    .unwrap();
    assert!(buffer.usage().contains(GpuBufferUsage::IMAGE));
    assert!(GpuImageObject::new(
        context_handle,
        buffer_handle,
        buffer.bytes(),
        32,
        32,
        128,
        GpuFormat::Bgra8Srgb,
    )
    .is_some());
    assert!(GpuImageObject::new(
        context_handle,
        buffer_handle,
        64,
        32,
        32,
        128,
        GpuFormat::Bgra8Srgb,
    )
    .is_none());

    let queue = GpuQueueObject::new(context_handle, GpuEngineClass::Compute, 2).unwrap();
    assert_eq!(queue.try_submit(1), Ok(()));
    assert_eq!(queue.try_submit(2), Ok(()));
    assert_eq!(queue.try_submit(3), Err(GpuQueueError::Full));
    assert_eq!(queue.complete(1), Ok(()));
    assert_eq!(queue.try_submit(3), Ok(()));
    assert_eq!(queue.complete(4), Err(GpuQueueError::InvalidCompletion));

    let pipeline =
        GpuPipelineObject::new(context_handle, GpuPipelineKind::Compute, 0x1234, 0x5678).unwrap();
    let _plan = GpuSubmissionPlanObject::new(
        queue_handle,
        pipeline_handle,
        4,
        2,
        2,
        pipeline.layout_hash(),
    )
    .unwrap();
    let timeline = GpuTimelineObject::new(context_handle, 0).unwrap();
    assert!(timeline.signal(1));
    assert!(!timeline.signal(1));

    let surface =
        SurfaceObject::new(owner, 32, 32, GpuFormat::Bgra8Srgb, &[image_a, image_b]).unwrap();
    let first = surface.acquire_image().unwrap();
    let second = surface.acquire_image().unwrap();
    assert_ne!(first.image, second.image);
    assert_eq!(
        surface.acquire_image(),
        Err(crate::objects::SurfaceError::NoFreeImage)
    );
    let damage = crate::objects::SurfaceDamage {
        x: 4,
        y: 5,
        width: 16,
        height: 12,
    };
    assert_eq!(surface.queue_present(first, 1, damage), Ok(()));
    assert_eq!(
        surface.release_image(first),
        Err(crate::objects::SurfaceError::InvalidState)
    );
    let (present_index, present_image, present_sequence, present_damage) =
        surface.begin_next_present().unwrap();
    assert_eq!(present_image, first.image);
    assert_eq!(present_sequence, 1);
    assert_eq!(present_damage, damage);
    assert_eq!(surface.complete_present(present_index, 1), Ok(()));
    assert_eq!(surface.submitted(), 1);
    assert_eq!(surface.completed(), 1);
    assert_eq!(
        surface.queue_present(first, 2, damage),
        Err(crate::objects::SurfaceError::InvalidState)
    );
    assert_eq!(surface.release_image(second), Ok(()));
    let recycled = surface.acquire_image().unwrap();
    let stale = if recycled.image == first.image { first } else { second };
    assert_ne!(recycled.acquire_id, stale.acquire_id);
    assert_eq!(
        surface.release_image(stale),
        Err(crate::objects::SurfaceError::StaleAcquire)
    );
    let invalid_damage = crate::objects::SurfaceDamage {
        x: 31,
        y: 0,
        width: 2,
        height: 1,
    };
    assert_eq!(
        surface.queue_present(recycled, 2, invalid_damage),
        Err(crate::objects::SurfaceError::InvalidImage)
    );
    assert_eq!(surface.queue_present(recycled, 2, damage), Ok(()));
    let (present_index, _, present_sequence, _) = surface.begin_next_present().unwrap();
    assert_eq!(surface.complete_present(present_index, present_sequence), Ok(()));
    assert_eq!(surface.completed(), 2);
    assert!(
        SurfaceObject::new(owner, 32, 32, GpuFormat::Bgra8Srgb, &[image_a, image_a],).is_none()
    );

    let token = crate::objects::CapabilityToken::from_raw((1u64 << 24) | 1)
        .unwrap()
        .raw();
    let mut descriptor = GpuSubmissionDescriptor::empty();
    descriptor.flags = GPU_SUBMIT_COMPUTE;
    descriptor.binding_count = 1;
    descriptor.plan_capability = token;
    descriptor.sequence = 1;
    descriptor.workgroup_x = 8;
    descriptor.workgroup_y = 8;
    descriptor.workgroup_z = 1;
    descriptor.bindings[0] = GpuBinding {
        capability: token,
        offset: 0,
        length: 4096,
        slot: 0,
        access: GPU_BINDING_READ | GPU_BINDING_WRITE,
        kind: GPU_BINDING_BUFFER,
        reserved: 0,
    };
    assert_eq!(validate_submission_descriptor(&descriptor), Ok(()));
    descriptor.bindings[1].length = 1;
    assert_eq!(
        validate_submission_descriptor(&descriptor),
        Err(GpuSubmissionError::NonCanonical)
    );
    descriptor.bindings[1] = GpuBinding::ZERO;
    descriptor.bindings[0].length = u64::MAX;
    descriptor.bindings[0].offset = 1;
    assert_eq!(
        validate_submission_descriptor(&descriptor),
        Err(GpuSubmissionError::InvalidBinding)
    );

    unsafe {
        let shared = crate::objects::SharedMemoryObject::allocate(
            owner,
            8192,
            crate::objects::MemoryFlags::READ
                | crate::objects::MemoryFlags::WRITE
                | crate::objects::MemoryFlags::SHARED,
            crate::objects::MemoryResidency::Pinned,
        )
        .expect("gpu test: shared allocation failed");
        let shared_ptr = Box::into_raw(Box::new(shared));
        let shared_ref: &'static crate::objects::SharedMemoryObject = &*shared_ptr;
        let mut first = crate::objects::AddressSpaceObject::new()
            .expect("gpu test: first address space failed");
        let mut second = crate::objects::AddressSpaceObject::new()
            .expect("gpu test: second address space failed");
        let first_address = crate::objects::USER_ADDRESS_BASE + 0x40_0000;
        let second_address = crate::objects::USER_ADDRESS_BASE + 0x80_0000;
        first
            .map_shared_memory(shared_ref, first_address, true)
            .expect("gpu test: first shared mapping failed");
        second
            .map_shared_memory(shared_ref, second_address, true)
            .expect("gpu test: second shared mapping failed");
        assert_eq!(shared_ref.mapping_count(), 2);
        assert_eq!(
            first.translate_user(first_address, crate::objects::UserAccess::Write),
            second.translate_user(second_address, crate::objects::UserAccess::Write)
        );
        drop(first);
        drop(second);
        assert_eq!(shared_ref.mapping_count(), 0);
        drop(Box::from_raw(shared_ptr));
    }
    crate::serial_log!("gpu objects + submission ABI: PASS");
}

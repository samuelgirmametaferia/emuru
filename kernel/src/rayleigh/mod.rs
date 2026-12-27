//! Rayleigh — Emuru's explicit graphics API.
//!
//! Rayleigh is shaped like Vulkan/D3D12: applications create images, buffers,
//! shaders and immutable pipelines up front, record command buffers in their
//! own memory, and submit them. Nothing is implicit: there is no global "current
//! colour", no hidden allocation in the draw path, and resource lifetime is
//! explicit (with process death as the final release boundary).
//!
//! Backends:
//! * **VirGL** — command buffers are validated and translated into Gallium
//!   command streams that the host GPU executes (QEMU `virtio-gpu-gl`).
//! * **Software** — the same command set, built-in shaders only, rasterised on
//!   the CPU (`soft.rs`), used when no 3D-capable device exists (bare metal,
//!   2D-only VMs).
//!
//! Syscall 12: `rdi = operation`, `r10 = request pointer`, `r8 = length`.

mod shaders;
pub mod soft;

use crate::driver::virtio_gpu::{self as vgpu, RlBacking, RlBox, RlResourceDesc};
use crate::sync::Spinlock;
use crate::usr::{
    self, Caller, SharedBuffer, ERR_FAULT, ERR_INVALID, ERR_NOMEM, ERR_NOSYS, ERR_PERM,
};

use alloc::collections::BTreeMap;
use alloc::vec::Vec;

// ---------------------------------------------------------------------------
// ABI (mirrored in libc/include/rayleigh.h)
// ---------------------------------------------------------------------------

pub const OP_QUERY: u64 = 0;
pub const OP_CREATE_IMAGE: u64 = 1;
pub const OP_CREATE_BUFFER: u64 = 2;
pub const OP_DESTROY: u64 = 3;
pub const OP_UPLOAD: u64 = 4;
pub const OP_CREATE_SHADER: u64 = 5;
pub const OP_CREATE_PIPELINE: u64 = 6;
pub const OP_SUBMIT: u64 = 7;
pub const OP_DISPLAY_ACQUIRE: u64 = 8;
pub const OP_DISPLAY_PRESENT: u64 = 9;
pub const OP_STATS: u64 = 10;
/// Reads an image the caller owns back from the GPU into its CPU mapping.
pub const OP_DOWNLOAD: u64 = 11;

pub const BACKEND_NONE: u32 = 0;
pub const BACKEND_VIRGL: u32 = 1;
pub const BACKEND_SOFTWARE: u32 = 2;

pub const FORMAT_BGRA8: u32 = 1;
pub const FORMAT_R8: u32 = 2;
pub const FORMAT_DEPTH: u32 = 3;
pub const FORMAT_RGBA8: u32 = 4;
/// Linear light and geometry, for programs that render in several passes.
/// GPU only: there is no CPU mapping and the software backend has no shaders
/// that could use them.
pub const FORMAT_RGBA16F: u32 = 5;
pub const FORMAT_RGBA32F: u32 = 6;

pub const USAGE_SAMPLED: u32 = 1;
pub const USAGE_RENDER: u32 = 2;
pub const USAGE_CPU: u32 = 4;

pub const BUFFER_VERTEX: u32 = 1;
pub const BUFFER_INDEX: u32 = 2;

pub const ATTR_FLOAT1: u32 = 1;
pub const ATTR_FLOAT2: u32 = 2;
pub const ATTR_FLOAT3: u32 = 3;
pub const ATTR_FLOAT4: u32 = 4;
pub const ATTR_UNORM8X4: u32 = 5;

pub const TOPOLOGY_TRIANGLES: u32 = 0;
pub const TOPOLOGY_TRIANGLE_STRIP: u32 = 1;
pub const TOPOLOGY_LINES: u32 = 2;

pub const BLEND_NONE: u32 = 0;
pub const BLEND_ALPHA: u32 = 1;
pub const BLEND_ADDITIVE: u32 = 2;
pub const BLEND_PREMULTIPLIED: u32 = 3;

pub const DEPTH_NONE: u32 = 0;
pub const DEPTH_TEST_WRITE: u32 = 1;
pub const DEPTH_TEST: u32 = 2;

pub const CULL_NONE: u32 = 0;
pub const CULL_BACK: u32 = 1;
pub const CULL_FRONT: u32 = 2;

pub const SHADER_VS_2D: u32 = 0xffff_0001;
pub const SHADER_FS_COLOR: u32 = 0xffff_0002;
pub const SHADER_FS_TEXTURE: u32 = 0xffff_0003;
pub const SHADER_FS_MASK: u32 = 0xffff_0004;
pub const SHADER_FS_SDF: u32 = 0xffff_0005;
pub const SHADER_VS_MESH: u32 = 0xffff_0006;
pub const SHADER_FS_LIT: u32 = 0xffff_0007;
pub const SHADER_FS_SDF_TEXT: u32 = 0xffff_0008;
const BUILTIN_SHADERS: [(u32, u32, &str); 8] = [
    (SHADER_VS_2D, STAGE_VERTEX, shaders::VS_2D),
    (SHADER_FS_COLOR, STAGE_FRAGMENT, shaders::FS_COLOR),
    (SHADER_FS_TEXTURE, STAGE_FRAGMENT, shaders::FS_TEXTURE),
    (SHADER_FS_MASK, STAGE_FRAGMENT, shaders::FS_MASK),
    (SHADER_FS_SDF, STAGE_FRAGMENT, shaders::FS_SDF),
    (SHADER_VS_MESH, STAGE_VERTEX, shaders::VS_MESH),
    (SHADER_FS_LIT, STAGE_FRAGMENT, shaders::FS_LIT),
    (SHADER_FS_SDF_TEXT, STAGE_FRAGMENT, shaders::FS_SDF_TEXT),
];

pub const STAGE_VERTEX: u32 = 0;
pub const STAGE_FRAGMENT: u32 = 1;

pub const CMD_BEGIN_PASS: u32 = 1;
pub const CMD_END_PASS: u32 = 2;
pub const CMD_VIEWPORT: u32 = 3;
pub const CMD_SCISSOR: u32 = 4;
pub const CMD_PIPELINE: u32 = 5;
pub const CMD_VERTEX_BUFFER: u32 = 6;
pub const CMD_INDEX_BUFFER: u32 = 7;
pub const CMD_TEXTURE: u32 = 8;
pub const CMD_CONSTANTS: u32 = 9;
pub const CMD_DRAW: u32 = 10;
pub const CMD_DRAW_INDEXED: u32 = 11;
pub const CMD_DRAW_INLINE: u32 = 12;
pub const CMD_COPY: u32 = 13;

pub const PASS_CLEAR_COLOR: u32 = 1;
pub const PASS_CLEAR_DEPTH: u32 = 2;

pub const SAMPLER_LINEAR: u32 = 1;
pub const SAMPLER_REPEAT: u32 = 2;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct DeviceInfo {
    pub version: u32,
    pub backend: u32,
    pub display_width: u32,
    pub display_height: u32,
    pub max_image_dimension: u32,
    pub cpu_count: u32,
    pub frames: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ImageRequest {
    pub width: u32,
    pub height: u32,
    pub format: u32,
    pub usage: u32,
    pub handle: u32,
    pub stride: u32,
    pub address: u64,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct BufferRequest {
    pub size: u32,
    pub usage: u32,
    pub handle: u32,
    pub reserved: u32,
    pub address: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct UploadRequest {
    pub handle: u32,
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ShaderRequest {
    pub stage: u32,
    pub length: u32,
    pub text: u64,
    pub handle: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct VertexAttribute {
    pub format: u32,
    pub offset: u32,
}

pub const MAX_ATTRIBUTES: usize = 8;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct PipelineRequest {
    pub vertex_shader: u32,
    pub fragment_shader: u32,
    pub stride: u32,
    pub attribute_count: u32,
    pub attributes: [VertexAttribute; MAX_ATTRIBUTES],
    pub topology: u32,
    pub blend: u32,
    pub depth: u32,
    pub cull: u32,
    pub handle: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SubmitRequest {
    pub commands: u64,
    pub bytes: u32,
    pub flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct DisplayRequest {
    pub image: u32,
    pub width: u32,
    pub height: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Stats {
    pub submits: u64,
    pub commands: u64,
    pub draws: u64,
    pub vertices: u64,
    pub presents: u64,
    pub bytes_streamed: u64,
    pub images: u32,
    pub buffers: u32,
    pub pipelines: u32,
    pub reserved: u32,
}

// ---------------------------------------------------------------------------
// Gallium / VirGL constants
// ---------------------------------------------------------------------------

/// Per-process VirGL contexts start here (1 and 2 belong to the legacy path).
const FIRST_CONTEXT_ID: u32 = 16;
const FIRST_RESOURCE_ID: u32 = 0x100;

const CCMD_CREATE_OBJECT: u32 = 1;
const CCMD_BIND_OBJECT: u32 = 2;
const CCMD_DESTROY_OBJECT: u32 = 3;
const CCMD_SET_VIEWPORT_STATE: u32 = 4;
const CCMD_SET_FRAMEBUFFER_STATE: u32 = 5;
const CCMD_SET_VERTEX_BUFFERS: u32 = 6;
const CCMD_CLEAR: u32 = 7;
const CCMD_DRAW_VBO: u32 = 8;
const CCMD_RESOURCE_INLINE_WRITE: u32 = 9;
const CCMD_SET_SAMPLER_VIEWS: u32 = 10;
const CCMD_SET_INDEX_BUFFER: u32 = 11;
const CCMD_SET_CONSTANT_BUFFER: u32 = 12;
const CCMD_SET_SCISSOR_STATE: u32 = 15;
const CCMD_BLIT: u32 = 16;
const CCMD_BIND_SAMPLER_STATES: u32 = 18;
const CCMD_BIND_SHADER: u32 = 31;

const OBJ_BLEND: u32 = 1;
const OBJ_RASTERIZER: u32 = 2;
const OBJ_DSA: u32 = 3;
const OBJ_SHADER: u32 = 4;
const OBJ_VERTEX_ELEMENTS: u32 = 5;
const OBJ_SAMPLER_VIEW: u32 = 6;
const OBJ_SAMPLER_STATE: u32 = 7;
const OBJ_SURFACE: u32 = 8;

const PIPE_TEXTURE_2D: u32 = 2;
const PIPE_BUFFER: u32 = 0;

const VFMT_B8G8R8A8_UNORM: u32 = 1;
/// GL_DEPTH24_STENCIL8; Z24_UNORM_S8_UINT (19) is not in vrend's format table.
const VFMT_DEPTH24_STENCIL8: u32 = 20;
const VFMT_R32_FLOAT: u32 = 28;
const VFMT_R32G32_FLOAT: u32 = 29;
const VFMT_R32G32B32_FLOAT: u32 = 30;
const VFMT_R32G32B32A32_FLOAT: u32 = 31;
const VFMT_R8_UNORM: u32 = 64;
const VFMT_R8G8B8A8_UNORM: u32 = 67;
const VFMT_R16G16B16A16_FLOAT: u32 = 94;
const VFMT_R16_UINT: u32 = 185;
const VFMT_R32_UINT: u32 = 193;

const BIND_DEPTH_STENCIL: u32 = 1 << 0;
const BIND_RENDER_TARGET: u32 = 1 << 1;
const BIND_SAMPLER_VIEW: u32 = 1 << 3;
const BIND_VERTEX_BUFFER: u32 = 1 << 4;
const BIND_INDEX_BUFFER: u32 = 1 << 5;
const BIND_SCANOUT: u32 = 1 << 18;

const PRIM_LINES: u32 = 1;
const PRIM_TRIANGLES: u32 = 4;
const PRIM_TRIANGLE_STRIP: u32 = 5;

const CLEAR_DEPTH: u32 = 1;
const CLEAR_STENCIL: u32 = 2;
const CLEAR_COLOR0: u32 = 4;

const SCANOUT_FLIP: bool = false;
const STREAM_BYTES: u32 = 8 * 1024 * 1024;
const MAX_COMMAND_BYTES: usize = 4 * 1024 * 1024;
const MAX_IMAGE_DIMENSION: u32 = 8192;
/// vec4s per shader stage.
const MAX_CONSTANTS: usize = 128;
const MAX_OBJECTS_PER_PROCESS: usize = 4096;
// One inline draw becomes a single VirGL RESOURCE_INLINE_WRITE, whose length
// (11 header dwords + data) must fit the 16-bit command length field. 256 KiB
// overflowed it, corrupting the host stream and poisoning the context.
const MAX_INLINE_BYTES: usize = (0xffff - 11) * 4;

const fn cmd0(command: u32, object: u32, length: u32) -> u32 {
    command | (object << 8) | (length << 16)
}

fn f(value: f32) -> u32 {
    value.to_bits()
}

// ---------------------------------------------------------------------------
// Object model
//
// Every process gets its own VirGL context: its shaders, pipelines and render
// state live there, so a malformed command from one application can only put
// that application's context into an error state — never the desktop's.
// Images that are shared (window contents) are attached to the consumer's
// context on demand, with a sampler view created in that context.
// ---------------------------------------------------------------------------

struct Context {
    id: u32,
    next_object: u32,
    builtin_objects: [u32; 8],
    samplers: [u32; 4],
    stream_resource: u32,
    stream_offset: u32,
}

struct Image {
    owner: u64,
    context: u32,
    shared_with: u64,
    width: u32,
    height: u32,
    format: u32,
    usage: u32,
    stride: u32,
    resource: u32,
    surface: u32,
    view: u32,
    /// (context id, sampler view) for consumers outside the owner's context.
    foreign_views: Vec<(u32, u32)>,
    scanout: bool,
    backing: Option<SharedBuffer>,
    /// Software backend: the image's contents.
    pixels: Option<soft::Surface>,
}

struct Buffer {
    owner: u64,
    size: u32,
    resource: u32,
    backing: SharedBuffer,
}

struct Shader {
    owner: u64,
    stage: u32,
    object: u32,
}

#[derive(Clone, Copy)]
struct Pipeline {
    owner: u64,
    vertex_shader: u32,
    fragment_shader: u32,
    builtin_vs: u32,
    builtin_fs: u32,
    stride: u32,
    attribute_count: u32,
    attributes: [VertexAttribute; MAX_ATTRIBUTES],
    topology: u32,
    blend: u32,
    depth: u32,
    cull: u32,
    vertex_elements: u32,
    blend_object: u32,
    dsa_object: u32,
    rasterizer_object: u32,
}

struct State {
    backend: u32,
    next_handle: u32,
    next_resource: u32,
    next_context: u32,
    contexts: BTreeMap<u64, Context>,
    images: BTreeMap<u32, Image>,
    buffers: BTreeMap<u32, Buffer>,
    shaders: BTreeMap<u32, Shader>,
    pipelines: BTreeMap<u32, Pipeline>,
    display_owner: u64,
    display_image: u32,
    display_width: u32,
    display_height: u32,
    scanout_bound: bool,
    stats: Stats,
}

impl State {
    const fn new() -> Self {
        Self {
            backend: BACKEND_NONE,
            next_handle: 1,
            next_resource: FIRST_RESOURCE_ID,
            next_context: FIRST_CONTEXT_ID,
            contexts: BTreeMap::new(),
            images: BTreeMap::new(),
            buffers: BTreeMap::new(),
            shaders: BTreeMap::new(),
            pipelines: BTreeMap::new(),
            display_owner: 0,
            display_image: 0,
            display_width: 0,
            display_height: 0,
            scanout_bound: false,
            stats: Stats {
                submits: 0,
                commands: 0,
                draws: 0,
                vertices: 0,
                presents: 0,
                bytes_streamed: 0,
                images: 0,
                buffers: 0,
                pipelines: 0,
                reserved: 0,
            },
        }
    }

    fn handle(&mut self) -> u32 {
        let handle = self.next_handle;
        self.next_handle = self.next_handle.wrapping_add(1).max(1);
        handle
    }

    fn resource(&mut self) -> u32 {
        let id = self.next_resource;
        self.next_resource += 1;
        id
    }

    fn owned_count(&self, pid: u64) -> usize {
        self.images.values().filter(|i| i.owner == pid).count()
            + self.buffers.values().filter(|b| b.owner == pid).count()
            + self.pipelines.values().filter(|p| p.owner == pid).count()
            + self.shaders.values().filter(|s| s.owner == pid).count()
    }

    fn can_sample(&self, image: &Image, pid: u64) -> bool {
        image.owner == pid || image.shared_with == pid || pid == self.display_owner
    }

    fn context_id(&self, pid: u64) -> u32 {
        self.contexts.get(&host_key(pid)).map(|c| c.id).unwrap_or(0)
    }

    fn object(&mut self, pid: u64) -> u32 {
        let context = self
            .contexts
            .get_mut(&host_key(pid))
            .expect("rayleigh: context exists");
        let id = context.next_object;
        context.next_object += 1;
        id
    }
}

static STATE: Spinlock<State> = Spinlock::new(State::new());

/// When true, every process records into one host context (objects are still
/// namespaced and validated by the kernel). Separate host contexts force the
/// host driver to synchronise whenever the compositor samples another
/// process's render target, which measured ~100 ms per composed frame.
const SHARED_HOST_CONTEXT: bool = true;

fn host_key(pid: u64) -> u64 {
    if SHARED_HOST_CONTEXT {
        0
    } else {
        pid
    }
}
static LAST_OPCODE: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);
static REJECTIONS: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);

/// Encoded VirGL command stream for one context, split at command boundaries.
struct Encoder {
    context: u32,
    words: Vec<u32>,
}

impl Encoder {
    fn new(context: u32) -> Self {
        Self {
            context,
            words: Vec::with_capacity(16 * 1024),
        }
    }

    fn push(&mut self, words: &[u32]) -> Result<(), u64> {
        if self.words.len() + words.len() > vgpu::RL_MAX_SUBMIT_DWORDS {
            self.flush(false)?;
        }
        self.words.extend_from_slice(words);
        Ok(())
    }

    fn flush(&mut self, fenced: bool) -> Result<(), u64> {
        if self.words.is_empty() {
            return Ok(());
        }
        let result = vgpu::rl_submit(self.context, &self.words, fenced);
        self.words.clear();
        result.map_err(|_| ERR_FAULT)
    }
}

fn encode_shader(encoder: &mut Encoder, object: u32, stage: u32, text: &[u8]) -> Result<(), u64> {
    // Text plus NUL terminator, padded to whole dwords.
    let bytes = text.len() + 1;
    let dwords = bytes.div_ceil(4);
    if dwords + 6 > 0xffff {
        return Err(ERR_INVALID);
    }
    let mut words = Vec::with_capacity(dwords + 6);
    words.push(cmd0(CCMD_CREATE_OBJECT, OBJ_SHADER, (dwords + 5) as u32));
    words.push(object);
    words.push(stage);
    words.push(bytes as u32); // offset/length, no continuation
    words.push(300.max(text.len() as u32 / 2)); // token budget
    words.push(0); // stream-output count
    let mut packed = alloc::vec![0u8; dwords * 4];
    packed[..text.len()].copy_from_slice(text);
    for chunk in packed.chunks_exact(4) {
        words.push(u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]));
    }
    encoder.push(&words)
}

fn attribute_format(format: u32) -> Option<u32> {
    Some(match format {
        ATTR_FLOAT1 => VFMT_R32_FLOAT,
        ATTR_FLOAT2 => VFMT_R32G32_FLOAT,
        ATTR_FLOAT3 => VFMT_R32G32B32_FLOAT,
        ATTR_FLOAT4 => VFMT_R32G32B32A32_FLOAT,
        ATTR_UNORM8X4 => VFMT_R8G8B8A8_UNORM,
        _ => return None,
    })
}

fn attribute_bytes(format: u32) -> u32 {
    match format {
        ATTR_FLOAT1 => 4,
        ATTR_FLOAT2 => 8,
        ATTR_FLOAT3 => 12,
        ATTR_FLOAT4 => 16,
        _ => 4,
    }
}

// ---------------------------------------------------------------------------
// Initialisation and contexts
// ---------------------------------------------------------------------------

/// Brings up the VirGL backend when available, otherwise the software one.
pub fn init() {
    let Some(display) = crate::display::info() else {
        return;
    };
    let mut state = STATE.lock();
    state.display_width = display.width;
    state.display_height = display.height;
    if vgpu::rl_available() {
        state.backend = BACKEND_VIRGL;
        match ensure_context(&mut state, 0) {
            Ok(()) => {
                crate::serial_log!(
                    "rayleigh: VirGL backend online ({}x{}, per-process contexts, {} built-in shaders)",
                    display.width,
                    display.height,
                    BUILTIN_SHADERS.len()
                );
                if let Err(error) = boot_frame(&mut state) {
                    crate::serial_log!("rayleigh: boot frame failed ({:#x})", error);
                }
                return;
            }
            Err(error) => {
                crate::serial_log!("rayleigh: VirGL init failed ({:#x}); using software", error)
            }
        }
    }
    state.backend = BACKEND_SOFTWARE;
    crate::serial_log!(
        "rayleigh: software backend online ({}x{}, {} CPU workers)",
        display.width,
        display.height,
        soft::worker_count()
    );
}

/// Creates the caller's GPU context with its built-in shaders, samplers and
/// vertex stream on first use.
fn ensure_context(state: &mut State, pid: u64) -> Result<(), u64> {
    let pid = host_key(pid);
    if state.backend != BACKEND_VIRGL || state.contexts.contains_key(&pid) {
        return Ok(());
    }
    let id = state.next_context;
    state.next_context += 1;
    vgpu::rl_create_context(id).map_err(|_| ERR_FAULT)?;
    let mut context = Context {
        id,
        next_object: 1,
        builtin_objects: [0; 8],
        samplers: [0; 4],
        stream_resource: 0,
        stream_offset: 0,
    };
    let mut encoder = Encoder::new(id);
    for (index, (_, stage, text)) in BUILTIN_SHADERS.iter().enumerate() {
        let object = context.next_object;
        context.next_object += 1;
        encode_shader(&mut encoder, object, *stage, text.as_bytes())?;
        context.builtin_objects[index] = object;
    }
    // Samplers: index = linear | repeat << 1.
    for index in 0..4u32 {
        let object = context.next_object;
        context.next_object += 1;
        let wrap = if index & 2 != 0 { 0 } else { 2 }; // REPEAT : CLAMP_TO_EDGE
        let filter = index & 1;
        let s0 = wrap | (wrap << 3) | (wrap << 6) | (filter << 9) | (2 << 11) | (filter << 13);
        encoder.push(&[
            cmd0(CCMD_CREATE_OBJECT, OBJ_SAMPLER_STATE, 9),
            object,
            s0,
            f(0.0),
            f(0.0),
            f(0.0),
            0,
            0,
            0,
            0,
        ])?;
        context.samplers[index as usize] = object;
    }
    encoder.flush(false)?;
    let stream = state.resource();
    vgpu::rl_create_resource(
        id,
        stream,
        RlResourceDesc {
            target: PIPE_BUFFER,
            format: VFMT_R8_UNORM,
            // vrend requires exactly one bind flag on buffers; GL itself lets
            // any buffer object back any binding point.
            bind: BIND_VERTEX_BUFFER,
            width: STREAM_BYTES,
            height: 1,
            depth: 1,
            array_size: 1,
            last_level: 0,
        },
    )
    .map_err(|_| ERR_FAULT)?;
    context.stream_resource = stream;
    state.contexts.insert(pid, context);
    Ok(())
}

pub fn backend() -> u32 {
    STATE.lock().backend
}

/// Frames presented to the display since boot.
pub fn presented_frames() -> u64 {
    STATE.lock().stats.presents
}

// ---------------------------------------------------------------------------
// Resource creation
// ---------------------------------------------------------------------------

fn image_virgl_format(format: u32) -> u32 {
    match format {
        FORMAT_RGBA8 => VFMT_R8G8B8A8_UNORM,
        FORMAT_R8 => VFMT_R8_UNORM,
        FORMAT_DEPTH => VFMT_DEPTH24_STENCIL8,
        FORMAT_RGBA16F => VFMT_R16G16B16A16_FLOAT,
        FORMAT_RGBA32F => VFMT_R32G32B32A32_FLOAT,
        _ => VFMT_B8G8R8A8_UNORM,
    }
}

fn create_image(state: &mut State, caller: Caller, request: &mut ImageRequest) -> Result<(), u64> {
    if request.width == 0
        || request.height == 0
        || request.width > MAX_IMAGE_DIMENSION
        || request.height > MAX_IMAGE_DIMENSION
        || request.usage & !(USAGE_SAMPLED | USAGE_RENDER | USAGE_CPU) != 0
        || request.usage == 0
    {
        return Err(ERR_INVALID);
    }
    if state.owned_count(caller.pid) >= MAX_OBJECTS_PER_PROCESS {
        return Err(ERR_NOMEM);
    }
    let (texel, bind) = match request.format {
        FORMAT_BGRA8 | FORMAT_RGBA8 => (4, 0),
        FORMAT_R8 => (1, 0),
        FORMAT_DEPTH => {
            if request.usage != USAGE_RENDER {
                return Err(ERR_INVALID);
            }
            (4, BIND_DEPTH_STENCIL)
        }
        FORMAT_RGBA16F | FORMAT_RGBA32F => {
            if state.backend != BACKEND_VIRGL || request.usage & USAGE_CPU != 0 {
                return Err(ERR_INVALID);
            }
            (
                if request.format == FORMAT_RGBA16F {
                    8
                } else {
                    16
                },
                0,
            )
        }
        _ => return Err(ERR_INVALID),
    };
    let stride = request.width * texel;
    let bytes = stride as u64 * request.height as u64;
    let backing = if request.usage & USAGE_CPU != 0 {
        Some(SharedBuffer::allocate(Some(caller), bytes, true)?)
    } else {
        None
    };
    let mut image = Image {
        owner: caller.pid,
        context: state.context_id(caller.pid),
        shared_with: 0,
        width: request.width,
        height: request.height,
        format: request.format,
        usage: request.usage,
        stride,
        resource: 0,
        surface: 0,
        view: 0,
        foreign_views: Vec::new(),
        scanout: false,
        backing,
        pixels: None,
    };
    if state.backend == BACKEND_VIRGL {
        let mut bind = bind;
        if request.usage & USAGE_SAMPLED != 0 {
            bind |= BIND_SAMPLER_VIEW;
        }
        if request.usage & USAGE_RENDER != 0 && request.format != FORMAT_DEPTH {
            bind |= BIND_RENDER_TARGET;
        }
        virgl_create_image(
            state,
            caller.pid,
            &mut image,
            image_virgl_format(request.format),
            bind,
        )?;
    } else {
        image.pixels = Some(soft::Surface::new(
            image.format,
            image.width,
            image.height,
        )?);
    }
    let handle = state.handle();
    request.handle = handle;
    request.stride = stride;
    request.address = image.backing.as_ref().map(|b| b.user_address).unwrap_or(0);
    request.bytes = image.backing.as_ref().map(|b| b.size()).unwrap_or(0);
    state.images.insert(handle, image);
    state.stats.images = state.images.len() as u32;
    Ok(())
}

fn sampler_view_words(view: u32, resource: u32, format: u32) -> [u32; 7] {
    let swizzle = if format == VFMT_R8_UNORM {
        0 // r, r, r, r: coverage masks read the same in every channel
    } else {
        (1 << 3) | (2 << 6) | (3 << 9)
    };
    [
        cmd0(CCMD_CREATE_OBJECT, OBJ_SAMPLER_VIEW, 6),
        view,
        resource,
        format,
        0,
        0,
        swizzle,
    ]
}

fn virgl_create_image(
    state: &mut State,
    pid: u64,
    image: &mut Image,
    format: u32,
    bind: u32,
) -> Result<(), u64> {
    let context = state.context_id(pid);
    let resource = state.resource();
    vgpu::rl_create_resource(
        context,
        resource,
        RlResourceDesc {
            target: PIPE_TEXTURE_2D,
            format,
            bind,
            width: image.width,
            height: image.height,
            depth: 1,
            array_size: 1,
            last_level: 0,
        },
    )
    .map_err(|_| ERR_FAULT)?;
    image.resource = resource;
    image.context = context;
    if let Some(backing) = image.backing.as_ref() {
        let ranges: Vec<RlBacking> = backing
            .extents()
            .map(|(physical, bytes)| RlBacking {
                physical,
                bytes: bytes as u32,
            })
            .collect();
        vgpu::rl_attach_backing(resource, &ranges).map_err(|_| ERR_FAULT)?;
    }
    let mut encoder = Encoder::new(context);
    if bind & (BIND_RENDER_TARGET | BIND_DEPTH_STENCIL) != 0 {
        let surface = state.object(pid);
        encoder.push(&[
            cmd0(CCMD_CREATE_OBJECT, OBJ_SURFACE, 5),
            surface,
            resource,
            format,
            0,
            0,
        ])?;
        image.surface = surface;
    }
    if bind & BIND_SAMPLER_VIEW != 0 {
        let view = state.object(pid);
        encoder.push(&sampler_view_words(view, resource, format))?;
        image.view = view;
    }
    encoder.flush(false)
}

/// Sampler view of `handle` usable from `pid`'s context (created on demand
/// for images owned by another process, e.g. window contents).
fn view_for(state: &mut State, pid: u64, handle: u32) -> Result<u32, u64> {
    let context = state.context_id(pid);
    let image = state.images.get(&handle).ok_or(ERR_INVALID)?;
    if image.view == 0 || !state.can_sample(image, pid) {
        return Err(ERR_PERM);
    }
    if image.context == context {
        return Ok(image.view);
    }
    if let Some((_, view)) = image.foreign_views.iter().find(|(c, _)| *c == context) {
        return Ok(*view);
    }
    let (resource, format) = (image.resource, image_virgl_format(image.format));
    vgpu::rl_attach_to_context(context, resource).map_err(|_| ERR_FAULT)?;
    let view = state.object(pid);
    vgpu::rl_submit(context, &sampler_view_words(view, resource, format), false)
        .map_err(|_| ERR_FAULT)?;
    state
        .images
        .get_mut(&handle)
        .ok_or(ERR_INVALID)?
        .foreign_views
        .push((context, view));
    Ok(view)
}

fn create_buffer(
    state: &mut State,
    caller: Caller,
    request: &mut BufferRequest,
) -> Result<(), u64> {
    if request.size == 0 || request.size > 64 * 1024 * 1024 || request.usage == 0 {
        return Err(ERR_INVALID);
    }
    if state.owned_count(caller.pid) >= MAX_OBJECTS_PER_PROCESS {
        return Err(ERR_NOMEM);
    }
    let backing = SharedBuffer::allocate(Some(caller), request.size as u64, true)?;
    let mut resource = 0;
    if state.backend == BACKEND_VIRGL {
        resource = state.resource();
        vgpu::rl_create_resource(
            state.context_id(caller.pid),
            resource,
            RlResourceDesc {
                target: PIPE_BUFFER,
                format: VFMT_R8_UNORM,
                bind: if request.usage == BUFFER_INDEX {
                    BIND_INDEX_BUFFER
                } else {
                    BIND_VERTEX_BUFFER
                },
                width: request.size,
                height: 1,
                depth: 1,
                array_size: 1,
                last_level: 0,
            },
        )
        .map_err(|_| ERR_FAULT)?;
        let ranges: Vec<RlBacking> = backing
            .extents()
            .map(|(physical, bytes)| RlBacking {
                physical,
                bytes: bytes as u32,
            })
            .collect();
        vgpu::rl_attach_backing(resource, &ranges).map_err(|_| ERR_FAULT)?;
    }
    let handle = state.handle();
    request.handle = handle;
    request.address = backing.user_address;
    state.buffers.insert(
        handle,
        Buffer {
            owner: caller.pid,
            size: request.size,
            resource,
            backing,
        },
    );
    state.stats.buffers = state.buffers.len() as u32;
    Ok(())
}

fn create_shader(
    state: &mut State,
    caller: Caller,
    request: &mut ShaderRequest,
) -> Result<(), u64> {
    if state.backend != BACKEND_VIRGL {
        // Custom programs need a real shader compiler; the software backend
        // only executes the documented built-in set.
        return Err(ERR_NOSYS);
    }
    if request.stage > STAGE_FRAGMENT || request.length == 0 || request.length > 60_000 {
        return Err(ERR_INVALID);
    }
    let text = usr::copy_in(request.text, request.length as usize)?;
    if text
        .iter()
        .any(|&byte| byte == 0 || byte > 0x7e && byte != b'\n')
    {
        return Err(ERR_INVALID);
    }
    let object = state.object(caller.pid);
    let mut encoder = Encoder::new(state.context_id(caller.pid));
    encode_shader(&mut encoder, object, request.stage, &text)?;
    encoder.flush(false)?;
    let handle = state.handle();
    state.shaders.insert(
        handle,
        Shader {
            owner: caller.pid,
            stage: request.stage,
            object,
        },
    );
    request.handle = handle;
    Ok(())
}

fn resolve_shader(state: &State, pid: u64, handle: u32, stage: u32) -> Result<(u32, u32), u64> {
    if let Some(index) = BUILTIN_SHADERS
        .iter()
        .position(|(id, s, _)| *id == handle && *s == stage)
    {
        let object = state
            .contexts
            .get(&host_key(pid))
            .map(|c| c.builtin_objects[index])
            .unwrap_or(0);
        return Ok((object, handle));
    }
    let shader = state.shaders.get(&handle).ok_or(ERR_INVALID)?;
    if shader.owner != pid || shader.stage != stage {
        return Err(ERR_PERM);
    }
    Ok((shader.object, 0))
}

fn create_pipeline(
    state: &mut State,
    caller: Caller,
    request: &mut PipelineRequest,
) -> Result<(), u64> {
    if request.attribute_count as usize > MAX_ATTRIBUTES
        || request.attribute_count == 0
        || request.stride == 0
        || request.stride > 256
        || request.topology > TOPOLOGY_LINES
        || request.blend > BLEND_PREMULTIPLIED
        || request.depth > DEPTH_TEST
        || request.cull > CULL_FRONT
    {
        return Err(ERR_INVALID);
    }
    for attribute in &request.attributes[..request.attribute_count as usize] {
        attribute_format(attribute.format).ok_or(ERR_INVALID)?;
        if attribute.offset + attribute_bytes(attribute.format) > request.stride {
            return Err(ERR_INVALID);
        }
    }
    if state.owned_count(caller.pid) >= MAX_OBJECTS_PER_PROCESS {
        return Err(ERR_NOMEM);
    }
    let (vs_object, builtin_vs) =
        resolve_shader(state, caller.pid, request.vertex_shader, STAGE_VERTEX)?;
    let (fs_object, builtin_fs) =
        resolve_shader(state, caller.pid, request.fragment_shader, STAGE_FRAGMENT)?;
    if state.backend == BACKEND_SOFTWARE && !soft::supports(builtin_vs, builtin_fs) {
        return Err(ERR_NOSYS);
    }
    let mut pipeline = Pipeline {
        owner: caller.pid,
        vertex_shader: vs_object,
        fragment_shader: fs_object,
        builtin_vs,
        builtin_fs,
        stride: request.stride,
        attribute_count: request.attribute_count,
        attributes: request.attributes,
        topology: request.topology,
        blend: request.blend,
        depth: request.depth,
        cull: request.cull,
        vertex_elements: 0,
        blend_object: 0,
        dsa_object: 0,
        rasterizer_object: 0,
    };
    if state.backend == BACKEND_VIRGL {
        let mut encoder = Encoder::new(state.context_id(caller.pid));
        let ve = state.object(caller.pid);
        let mut words = alloc::vec![
            cmd0(
                CCMD_CREATE_OBJECT,
                OBJ_VERTEX_ELEMENTS,
                request.attribute_count * 4 + 1
            ),
            ve
        ];
        for attribute in &request.attributes[..request.attribute_count as usize] {
            words.extend_from_slice(&[
                attribute.offset,
                0,
                0,
                attribute_format(attribute.format).unwrap(),
            ]);
        }
        encoder.push(&words)?;
        pipeline.vertex_elements = ve;

        // Blend: factor encodings from p_defines.h.
        const ONE: u32 = 1;
        const SRC_ALPHA: u32 = 3;
        const INV_SRC_ALPHA: u32 = 0x13;
        let rt = match request.blend {
            BLEND_ALPHA => {
                1 | (SRC_ALPHA << 4) | (INV_SRC_ALPHA << 9) | (ONE << 17) | (INV_SRC_ALPHA << 22)
            }
            BLEND_ADDITIVE => 1 | (SRC_ALPHA << 4) | (ONE << 9) | (ONE << 17) | (ONE << 22),
            BLEND_PREMULTIPLIED => {
                1 | (ONE << 4) | (INV_SRC_ALPHA << 9) | (ONE << 17) | (INV_SRC_ALPHA << 22)
            }
            _ => 0,
        } | (0xf << 27);
        let blend = state.object(caller.pid);
        encoder.push(&[
            cmd0(CCMD_CREATE_OBJECT, OBJ_BLEND, 11),
            blend,
            0,
            0,
            rt,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
        ])?;
        pipeline.blend_object = blend;

        let dsa = state.object(caller.pid);
        let s0 = match request.depth {
            DEPTH_TEST_WRITE => 1 | (1 << 1) | (3 << 2), // enabled, write, LEQUAL
            DEPTH_TEST => 1 | (3 << 2),
            _ => 0,
        };
        encoder.push(&[cmd0(CCMD_CREATE_OBJECT, OBJ_DSA, 5), dsa, s0, 0, 0, 0])?;
        pipeline.dsa_object = dsa;

        let rasterizer = state.object(caller.pid);
        let cull = match request.cull {
            CULL_BACK => 2,
            CULL_FRONT => 1,
            _ => 0,
        };
        // depth_clip | cull | scissor | front_ccw | half_pixel_center
        let s0 = (1 << 1) | (cull << 8) | (1 << 14) | (1 << 15) | (1 << 29);
        encoder.push(&[
            cmd0(CCMD_CREATE_OBJECT, OBJ_RASTERIZER, 9),
            rasterizer,
            s0,
            f(1.0),
            0,
            0,
            f(1.0),
            0,
            0,
            0,
        ])?;
        pipeline.rasterizer_object = rasterizer;
        encoder.flush(false)?;
    }
    let handle = state.handle();
    state.pipelines.insert(handle, pipeline);
    state.stats.pipelines = state.pipelines.len() as u32;
    request.handle = handle;
    Ok(())
}

fn destroy(state: &mut State, pid: u64, handle: u32) -> Result<(), u64> {
    if let Some(image) = state.images.get(&handle) {
        if image.owner != pid || image.scanout {
            return Err(ERR_PERM);
        }
        let image = state.images.remove(&handle).unwrap();
        release_image(state, image);
        return Ok(());
    }
    if let Some(buffer) = state.buffers.get(&handle) {
        if buffer.owner != pid {
            return Err(ERR_PERM);
        }
        let buffer = state.buffers.remove(&handle).unwrap();
        if buffer.resource != 0 {
            let _ = vgpu::rl_destroy_resource(state.context_id(pid), buffer.resource);
        }
        return Ok(());
    }
    if let Some(pipeline) = state.pipelines.get(&handle) {
        if pipeline.owner != pid {
            return Err(ERR_PERM);
        }
        let pipeline = state.pipelines.remove(&handle).unwrap();
        release_pipeline(state, &pipeline);
        return Ok(());
    }
    if let Some(shader) = state.shaders.get(&handle) {
        if shader.owner != pid {
            return Err(ERR_PERM);
        }
        let shader = state.shaders.remove(&handle).unwrap();
        if state.backend == BACKEND_VIRGL {
            let _ = vgpu::rl_submit(
                state.context_id(pid),
                &[cmd0(CCMD_DESTROY_OBJECT, OBJ_SHADER, 1), shader.object],
                false,
            );
        }
        return Ok(());
    }
    Err(ERR_INVALID)
}

fn release_image(state: &mut State, image: Image) {
    if state.backend == BACKEND_VIRGL && image.resource != 0 {
        let mut words = Vec::new();
        if image.surface != 0 {
            words.extend_from_slice(&[cmd0(CCMD_DESTROY_OBJECT, OBJ_SURFACE, 1), image.surface]);
        }
        if image.view != 0 {
            words.extend_from_slice(&[cmd0(CCMD_DESTROY_OBJECT, OBJ_SAMPLER_VIEW, 1), image.view]);
        }
        if !words.is_empty() {
            let _ = vgpu::rl_submit(image.context, &words, false);
        }
        for (context, view) in &image.foreign_views {
            let _ = vgpu::rl_submit(
                *context,
                &[cmd0(CCMD_DESTROY_OBJECT, OBJ_SAMPLER_VIEW, 1), *view],
                false,
            );
            let _ = vgpu::rl_detach_from_context(*context, image.resource);
        }
        let _ = vgpu::rl_destroy_resource(image.context, image.resource);
    }
    drop(image);
}

fn release_pipeline(state: &mut State, pipeline: &Pipeline) {
    if state.backend == BACKEND_VIRGL {
        let _ = vgpu::rl_submit(
            state.context_id(pipeline.owner),
            &[
                cmd0(CCMD_DESTROY_OBJECT, OBJ_VERTEX_ELEMENTS, 1),
                pipeline.vertex_elements,
                cmd0(CCMD_DESTROY_OBJECT, OBJ_BLEND, 1),
                pipeline.blend_object,
                cmd0(CCMD_DESTROY_OBJECT, OBJ_DSA, 1),
                pipeline.dsa_object,
                cmd0(CCMD_DESTROY_OBJECT, OBJ_RASTERIZER, 1),
                pipeline.rasterizer_object,
            ],
            false,
        );
    }
}

/// Process death: destroy everything the process owned, then its context.
pub fn release_pid(pid: u64) {
    let mut state = STATE.lock();
    let images: Vec<u32> = state
        .images
        .iter()
        .filter(|(_, image)| image.owner == pid && !image.scanout)
        .map(|(handle, _)| *handle)
        .collect();
    for handle in images {
        if let Some(image) = state.images.remove(&handle) {
            release_image(&mut state, image);
        }
    }
    let context = state.context_id(pid);
    for image in state.images.values_mut() {
        if image.shared_with == pid {
            image.shared_with = 0;
        }
        // Views a dead consumer created die with its context.
        image.foreign_views.retain(|(c, _)| *c != context);
    }
    let buffers: Vec<u32> = state
        .buffers
        .iter()
        .filter(|(_, buffer)| buffer.owner == pid)
        .map(|(handle, _)| *handle)
        .collect();
    for handle in buffers {
        if let Some(buffer) = state.buffers.remove(&handle) {
            if buffer.resource != 0 {
                let _ = vgpu::rl_destroy_resource(context, buffer.resource);
            }
        }
    }
    let pipelines: Vec<u32> = state
        .pipelines
        .iter()
        .filter(|(_, pipeline)| pipeline.owner == pid)
        .map(|(handle, _)| *handle)
        .collect();
    for handle in pipelines {
        if let Some(pipeline) = state.pipelines.remove(&handle) {
            release_pipeline(&mut state, &pipeline);
        }
    }
    let shaders: Vec<u32> = state
        .shaders
        .iter()
        .filter(|(_, shader)| shader.owner == pid)
        .map(|(handle, _)| *handle)
        .collect();
    for handle in shaders {
        if let Some(shader) = state.shaders.remove(&handle) {
            if state.backend == BACKEND_VIRGL {
                let _ = vgpu::rl_submit(
                    context,
                    &[cmd0(CCMD_DESTROY_OBJECT, OBJ_SHADER, 1), shader.object],
                    false,
                );
            }
        }
    }
    if state.display_owner == pid {
        state.display_owner = 0;
        if state.backend == BACKEND_VIRGL && state.scanout_bound {
            let _ = vgpu::rl_restore_legacy_scanout();
            state.scanout_bound = false;
        }
    }
    if host_key(pid) == pid && pid != 0 {
        if let Some(context) = state.contexts.remove(&pid) {
            let _ = vgpu::rl_destroy_resource(context.id, context.stream_resource);
            let _ = vgpu::rl_destroy_context(context.id);
        }
    } else if SHARED_HOST_CONTEXT && state.backend == BACKEND_VIRGL {
        // Shared context: delete the dead process's pipeline/shader objects
        // explicitly (they are not reclaimed by a context teardown).
    }
    state.stats.images = state.images.len() as u32;
    state.stats.buffers = state.buffers.len() as u32;
    state.stats.pipelines = state.pipelines.len() as u32;
}

/// Lets `with_pid` sample `image` (window content handed to the compositor).
pub fn share_image(owner: u64, handle: u32, with_pid: u64) -> bool {
    let mut state = STATE.lock();
    match state.images.get_mut(&handle) {
        Some(image) if image.owner == owner && image.usage & USAGE_SAMPLED != 0 => {
            image.shared_with = with_pid;
            true
        }
        _ => false,
    }
}

pub fn image_size(handle: u32) -> Option<(u32, u32)> {
    STATE
        .lock()
        .images
        .get(&handle)
        .map(|image| (image.width, image.height))
}

// ---------------------------------------------------------------------------
// Uploads
// ---------------------------------------------------------------------------

fn upload(state: &mut State, pid: u64, request: &UploadRequest) -> Result<(), u64> {
    let context = state.context_id(pid);
    if let Some(image) = state.images.get(&request.handle) {
        if image.owner != pid || image.backing.is_none() {
            return Err(ERR_PERM);
        }
        let (x, y, mut w, mut h) = (request.x, request.y, request.width, request.height);
        if w == 0 || h == 0 {
            w = image.width;
            h = image.height;
        }
        if x >= image.width || y >= image.height || x + w > image.width || y + h > image.height {
            return Err(ERR_INVALID);
        }
        if state.backend == BACKEND_VIRGL {
            let texel = image.stride / image.width;
            vgpu::rl_transfer_to_host(
                context,
                image.resource,
                RlBox {
                    x,
                    y,
                    z: 0,
                    w,
                    h,
                    d: 1,
                },
                y as u64 * image.stride as u64 + x as u64 * texel as u64,
                image.stride,
            )
            .map_err(|_| ERR_FAULT)?;
        }
        if state.backend == BACKEND_SOFTWARE {
            let image = state.images.get_mut(&request.handle).ok_or(ERR_INVALID)?;
            if let (Some(surface), Some(backing)) = (image.pixels.as_mut(), image.backing.as_ref()) {
                let (x, y, w, h) = (x as usize, y as usize, w as usize, h as usize);
                surface.upload(backing, image.format, x, y, w, h);
            }
        }
        return Ok(());
    }
    if let Some(buffer) = state.buffers.get(&request.handle) {
        if buffer.owner != pid {
            return Err(ERR_PERM);
        }
        let (offset, mut length) = (request.x, request.width);
        if length == 0 {
            length = buffer.size;
        }
        if offset >= buffer.size || offset + length > buffer.size {
            return Err(ERR_INVALID);
        }
        if state.backend == BACKEND_VIRGL {
            vgpu::rl_transfer_to_host(
                context,
                buffer.resource,
                RlBox {
                    x: offset,
                    y: 0,
                    z: 0,
                    w: length,
                    h: 1,
                    d: 1,
                },
                offset as u64,
                0,
            )
            .map_err(|_| ERR_FAULT)?;
        }
        return Ok(());
    }
    Err(ERR_INVALID)
}

/// The reverse of upload, for images only: the caller's own CPU-visible image
/// gets the GPU's current contents (e.g. a frame it rendered offscreen).
fn download(state: &mut State, pid: u64, request: &UploadRequest) -> Result<(), u64> {
    let context = state.context_id(pid);
    let image = state.images.get(&request.handle).ok_or(ERR_INVALID)?;
    if image.owner != pid || image.backing.is_none() {
        return Err(ERR_PERM);
    }
    let (x, y, mut w, mut h) = (request.x, request.y, request.width, request.height);
    if w == 0 || h == 0 {
        w = image.width;
        h = image.height;
    }
    if x >= image.width || y >= image.height || x + w > image.width || y + h > image.height {
        return Err(ERR_INVALID);
    }
    if state.backend == BACKEND_VIRGL {
        let texel = image.stride / image.width;
        vgpu::rl_transfer_from_host(
            context,
            image.resource,
            RlBox {
                x,
                y,
                z: 0,
                w,
                h,
                d: 1,
            },
            y as u64 * image.stride as u64 + x as u64 * texel as u64,
            image.stride,
        )
        .map_err(|_| ERR_FAULT)?;
    }
    if state.backend == BACKEND_SOFTWARE {
        if let (Some(surface), Some(backing)) = (image.pixels.as_ref(), image.backing.as_ref()) {
            let (x, y, w, h) = (x as usize, y as usize, w as usize, h as usize);
            surface.download(backing, image.format, x, y, w, h);
        }
    }
    Ok(())
}

// ---------------------------------------------------------------------------
// Command buffer translation (VirGL)
// ---------------------------------------------------------------------------

struct Recorder {
    target_width: u32,
    target_height: u32,
    flip: bool,
    pipeline: Option<Pipeline>,
    in_pass: bool,
}

fn read_word(words: &[u32], index: usize) -> u32 {
    words.get(index).copied().unwrap_or(0)
}

fn virgl_viewport(
    encoder: &mut Encoder,
    rec: &Recorder,
    x: f32,
    y: f32,
    w: f32,
    h: f32,
    near: f32,
    far: f32,
) -> Result<(), u64> {
    let half_depth = (far - near) * 0.5;
    let (scale_y, translate_y) = if rec.flip {
        (-h * 0.5, rec.target_height as f32 - (y + h * 0.5))
    } else {
        (h * 0.5, y + h * 0.5)
    };
    encoder.push(&[
        cmd0(CCMD_SET_VIEWPORT_STATE, 0, 7),
        0,
        f(w * 0.5),
        f(scale_y),
        f(half_depth),
        f(x + w * 0.5),
        f(translate_y),
        f(near + half_depth),
    ])
}

fn virgl_scissor(
    encoder: &mut Encoder,
    rec: &Recorder,
    x: u32,
    y: u32,
    w: u32,
    h: u32,
) -> Result<(), u64> {
    let x0 = x.min(rec.target_width);
    let x1 = x.saturating_add(w).min(rec.target_width);
    let y0 = y.min(rec.target_height);
    let y1 = y.saturating_add(h).min(rec.target_height);
    let (min_y, max_y) = if rec.flip {
        (rec.target_height - y1, rec.target_height - y0)
    } else {
        (y0, y1)
    };
    encoder.push(&[
        cmd0(CCMD_SET_SCISSOR_STATE, 0, 3),
        0,
        x0 | (min_y << 16),
        x1 | (max_y << 16),
    ])
}

fn virgl_bind_pipeline(
    encoder: &mut Encoder,
    rec: &Recorder,
    pipeline: &Pipeline,
) -> Result<(), u64> {
    encoder.push(&[
        cmd0(CCMD_BIND_SHADER, 0, 2),
        pipeline.vertex_shader,
        STAGE_VERTEX,
        cmd0(CCMD_BIND_SHADER, 0, 2),
        pipeline.fragment_shader,
        STAGE_FRAGMENT,
        cmd0(CCMD_BIND_OBJECT, OBJ_VERTEX_ELEMENTS, 1),
        pipeline.vertex_elements,
        cmd0(CCMD_BIND_OBJECT, OBJ_BLEND, 1),
        pipeline.blend_object,
        cmd0(CCMD_BIND_OBJECT, OBJ_DSA, 1),
        pipeline.dsa_object,
        cmd0(CCMD_BIND_OBJECT, OBJ_RASTERIZER, 1),
        pipeline.rasterizer_object,
    ])?;
    if pipeline.builtin_vs == SHADER_VS_2D && rec.in_pass {
        set_2d_constants(encoder, rec)?;
    }
    Ok(())
}

fn set_2d_constants(encoder: &mut Encoder, rec: &Recorder) -> Result<(), u64> {
    let w = rec.target_width.max(1) as f32;
    let h = rec.target_height.max(1) as f32;
    encoder.push(&[
        cmd0(CCMD_SET_CONSTANT_BUFFER, 0, 6),
        STAGE_VERTEX,
        0,
        f(2.0 / w),
        f(2.0 / h),
        f(-1.0),
        f(-1.0),
    ])
}

fn primitive(topology: u32) -> u32 {
    match topology {
        TOPOLOGY_TRIANGLE_STRIP => PRIM_TRIANGLE_STRIP,
        TOPOLOGY_LINES => PRIM_LINES,
        _ => PRIM_TRIANGLES,
    }
}

fn draw_vbo(
    encoder: &mut Encoder,
    mode: u32,
    start: u32,
    count: u32,
    indexed: bool,
    bias: i32,
) -> Result<(), u64> {
    encoder.push(&[
        cmd0(CCMD_DRAW_VBO, 0, 12),
        start,
        count,
        mode,
        indexed as u32,
        1,
        bias as u32,
        0,
        0,
        0,
        if indexed { 0 } else { start },
        if indexed {
            0x00ff_ffff
        } else {
            start + count.saturating_sub(1)
        },
        0,
    ])
}

fn translate_virgl(state: &mut State, pid: u64, words: &[u32]) -> Result<u64, u64> {
    let context_id = state.context_id(pid);
    let mut encoder = Encoder::new(context_id);
    let mut rec = Recorder {
        target_width: 0,
        target_height: 0,
        flip: false,
        pipeline: None,
        in_pass: false,
    };
    let mut index = 0usize;
    let mut commands = 0u64;
    while index < words.len() {
        let header = words[index];
        let opcode = header & 0xffff;
        let length = (header >> 16) as usize;
        if length == 0 || index + length > words.len() {
            return Err(ERR_INVALID);
        }
        let args = &words[index + 1..index + length];
        commands += 1;
        LAST_OPCODE.store(
            opcode | ((commands as u32) << 16),
            core::sync::atomic::Ordering::Relaxed,
        );
        match opcode {
            CMD_BEGIN_PASS => {
                if args.len() < 8 {
                    return Err(ERR_INVALID);
                }
                let color = state.images.get(&args[0]).ok_or(ERR_INVALID)?;
                if color.owner != pid || color.context != context_id {
                    return Err(ERR_PERM);
                }
                if color.surface == 0 || color.format == FORMAT_DEPTH {
                    return Err(ERR_INVALID);
                }
                let (target_width, target_height, color_surface, flip) =
                    (color.width, color.height, color.surface, color.scanout);
                let mut depth_surface = 0;
                if args[1] != 0 {
                    let depth = state.images.get(&args[1]).ok_or(ERR_INVALID)?;
                    if depth.owner != pid || depth.format != FORMAT_DEPTH {
                        return Err(ERR_PERM);
                    }
                    if depth.width < target_width || depth.height < target_height {
                        return Err(ERR_INVALID);
                    }
                    depth_surface = depth.surface;
                }
                rec.target_width = target_width;
                rec.target_height = target_height;
                // QEMU presents VirGL scanouts top-down (verified by capture),
                // so no render-time flip is required.
                rec.flip = flip && SCANOUT_FLIP;
                rec.in_pass = true;
                encoder.push(&[
                    cmd0(CCMD_SET_FRAMEBUFFER_STATE, 0, 3),
                    1,
                    depth_surface,
                    color_surface,
                ])?;
                virgl_viewport(
                    &mut encoder,
                    &rec,
                    0.0,
                    0.0,
                    target_width as f32,
                    target_height as f32,
                    0.0,
                    1.0,
                )?;
                virgl_scissor(&mut encoder, &rec, 0, 0, target_width, target_height)?;
                let flags = args[2];
                let mut buffers = 0;
                if flags & PASS_CLEAR_COLOR != 0 {
                    buffers |= CLEAR_COLOR0;
                }
                if flags & PASS_CLEAR_DEPTH != 0 && depth_surface != 0 {
                    buffers |= CLEAR_DEPTH | CLEAR_STENCIL;
                }
                if buffers != 0 {
                    let depth = f32::from_bits(args[7]) as f64;
                    let depth_bits = depth.to_bits();
                    encoder.push(&[
                        cmd0(CCMD_CLEAR, 0, 8),
                        buffers,
                        args[3],
                        args[4],
                        args[5],
                        args[6],
                        depth_bits as u32,
                        (depth_bits >> 32) as u32,
                        0,
                    ])?;
                }
                if let Some(pipeline) = rec.pipeline {
                    if pipeline.builtin_vs == SHADER_VS_2D {
                        set_2d_constants(&mut encoder, &rec)?;
                    }
                }
            }
            CMD_END_PASS => {
                rec.in_pass = false;
            }
            CMD_VIEWPORT => {
                if args.len() < 6 || !rec.in_pass {
                    return Err(ERR_INVALID);
                }
                let v: [f32; 6] = core::array::from_fn(|i| f32::from_bits(args[i]));
                if v.iter().any(|x| !x.is_finite()) {
                    return Err(ERR_INVALID);
                }
                virgl_viewport(&mut encoder, &rec, v[0], v[1], v[2], v[3], v[4], v[5])?;
            }
            CMD_SCISSOR => {
                if args.len() < 4 || !rec.in_pass {
                    return Err(ERR_INVALID);
                }
                if args[2] == 0 || args[3] == 0 {
                    virgl_scissor(
                        &mut encoder,
                        &rec,
                        0,
                        0,
                        rec.target_width,
                        rec.target_height,
                    )?;
                } else {
                    virgl_scissor(&mut encoder, &rec, args[0], args[1], args[2], args[3])?;
                }
            }
            CMD_PIPELINE => {
                let pipeline = *state
                    .pipelines
                    .get(&read_word(args, 0))
                    .ok_or(ERR_INVALID)?;
                if pipeline.owner != pid {
                    return Err(ERR_PERM);
                }
                virgl_bind_pipeline(&mut encoder, &rec, &pipeline)?;
                rec.pipeline = Some(pipeline);
            }
            CMD_VERTEX_BUFFER => {
                let pipeline = rec.pipeline.ok_or(ERR_INVALID)?;
                let buffer = state.buffers.get(&read_word(args, 0)).ok_or(ERR_INVALID)?;
                if buffer.owner != pid || read_word(args, 1) >= buffer.size {
                    return Err(ERR_PERM);
                }
                encoder.push(&[
                    cmd0(CCMD_SET_VERTEX_BUFFERS, 0, 3),
                    pipeline.stride,
                    read_word(args, 1),
                    buffer.resource,
                ])?;
            }
            CMD_INDEX_BUFFER => {
                let buffer = state.buffers.get(&read_word(args, 0)).ok_or(ERR_INVALID)?;
                let size = read_word(args, 2);
                if buffer.owner != pid
                    || read_word(args, 1) >= buffer.size
                    || !(size == 2 || size == 4)
                {
                    return Err(ERR_PERM);
                }
                encoder.push(&[
                    cmd0(CCMD_SET_INDEX_BUFFER, 0, 3),
                    buffer.resource,
                    size,
                    read_word(args, 1),
                ])?;
            }
            CMD_TEXTURE => {
                let slot = read_word(args, 0);
                if slot >= 8 {
                    return Err(ERR_INVALID);
                }
                let view = view_for(state, pid, read_word(args, 1))?;
                let sampler = state
                    .contexts
                    .get(&host_key(pid))
                    .map(|c| c.samplers[(read_word(args, 2) & 3) as usize])
                    .unwrap_or(0);
                encoder.push(&[
                    cmd0(CCMD_SET_SAMPLER_VIEWS, 0, 3),
                    STAGE_FRAGMENT,
                    slot,
                    view,
                    cmd0(CCMD_BIND_SAMPLER_STATES, 0, 3),
                    STAGE_FRAGMENT,
                    slot,
                    sampler,
                ])?;
            }
            CMD_CONSTANTS => {
                let stage = read_word(args, 0);
                let count = read_word(args, 1) as usize;
                if stage > STAGE_FRAGMENT
                    || count == 0
                    || count > MAX_CONSTANTS
                    || args.len() < 2 + count * 4
                {
                    return Err(ERR_INVALID);
                }
                let mut words = Vec::with_capacity(3 + count * 4);
                words.push(cmd0(CCMD_SET_CONSTANT_BUFFER, 0, (count * 4 + 2) as u32));
                words.push(stage);
                words.push(0);
                words.extend_from_slice(&args[2..2 + count * 4]);
                encoder.push(&words)?;
            }
            CMD_DRAW => {
                let pipeline = rec.pipeline.ok_or(ERR_INVALID)?;
                if !rec.in_pass {
                    return Err(ERR_INVALID);
                }
                let count = read_word(args, 1);
                draw_vbo(
                    &mut encoder,
                    primitive(pipeline.topology),
                    read_word(args, 0),
                    count,
                    false,
                    0,
                )?;
                state.stats.draws += 1;
                state.stats.vertices += count as u64;
            }
            CMD_DRAW_INDEXED => {
                let pipeline = rec.pipeline.ok_or(ERR_INVALID)?;
                if !rec.in_pass {
                    return Err(ERR_INVALID);
                }
                let count = read_word(args, 1);
                draw_vbo(
                    &mut encoder,
                    primitive(pipeline.topology),
                    read_word(args, 0),
                    count,
                    true,
                    read_word(args, 2) as i32,
                )?;
                state.stats.draws += 1;
                state.stats.vertices += count as u64;
            }
            CMD_DRAW_INLINE => {
                let pipeline = rec.pipeline.ok_or(ERR_INVALID)?;
                let count = read_word(args, 0);
                let bytes = count as usize * pipeline.stride as usize;
                if !rec.in_pass
                    || count == 0
                    || bytes > MAX_INLINE_BYTES
                    || args.len() < 1 + bytes.div_ceil(4)
                {
                    return Err(ERR_INVALID);
                }
                let dwords = bytes.div_ceil(4);
                let aligned = (bytes as u32 + 255) & !255;
                let context = state.contexts.get_mut(&host_key(pid)).ok_or(ERR_INVALID)?;
                if context.stream_offset + aligned > STREAM_BYTES {
                    context.stream_offset = 0;
                }
                let offset = context.stream_offset;
                context.stream_offset += aligned;
                let stream = context.stream_resource;
                let mut words = Vec::with_capacity(12 + dwords);
                words.extend_from_slice(&[
                    cmd0(CCMD_RESOURCE_INLINE_WRITE, 0, (11 + dwords) as u32),
                    stream,
                    0,
                    0,
                    0,
                    0,
                    offset,
                    0,
                    0,
                    bytes as u32,
                    1,
                    1,
                ]);
                words.extend_from_slice(&args[1..1 + dwords]);
                encoder.push(&words)?;
                encoder.push(&[
                    cmd0(CCMD_SET_VERTEX_BUFFERS, 0, 3),
                    pipeline.stride,
                    offset,
                    stream,
                ])?;
                draw_vbo(
                    &mut encoder,
                    primitive(pipeline.topology),
                    0,
                    count,
                    false,
                    0,
                )?;
                state.stats.draws += 1;
                state.stats.vertices += count as u64;
                state.stats.bytes_streamed += bytes as u64;
            }
            CMD_COPY => {
                if args.len() < 8 {
                    return Err(ERR_INVALID);
                }
                let source = state.images.get(&args[0]).ok_or(ERR_INVALID)?;
                let destination = state.images.get(&args[1]).ok_or(ERR_INVALID)?;
                if source.owner != pid || destination.owner != pid || destination.scanout {
                    return Err(ERR_PERM);
                }
                let (sx, sy, w, h, dx, dy) = (args[2], args[3], args[4], args[5], args[6], args[7]);
                if sx + w > source.width
                    || sy + h > source.height
                    || dx + w > destination.width
                    || dy + h > destination.height
                {
                    return Err(ERR_INVALID);
                }
                encoder.push(&[
                    cmd0(CCMD_BLIT, 0, 21),
                    0xf,
                    0,
                    0,
                    destination.resource,
                    0,
                    image_virgl_format(destination.format),
                    dx,
                    dy,
                    0,
                    w,
                    h,
                    1,
                    source.resource,
                    0,
                    image_virgl_format(source.format),
                    sx,
                    sy,
                    0,
                    w,
                    h,
                    1,
                ])?;
            }
            _ => return Err(ERR_INVALID),
        }
        index += length;
    }
    encoder.flush(false)?;
    Ok(commands)
}

fn submit(state: &mut State, pid: u64, request: &SubmitRequest) -> Result<u64, u64> {
    if request.bytes == 0 || request.bytes as usize > MAX_COMMAND_BYTES || request.bytes & 3 != 0 {
        return Err(ERR_INVALID);
    }
    let bytes = usr::copy_in(request.commands, request.bytes as usize)?;
    let words: Vec<u32> = bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    let result = match state.backend {
        BACKEND_VIRGL => translate_virgl(state, pid, &words),
        BACKEND_SOFTWARE => soft::execute(state, pid, &words),
        _ => return Err(ERR_NOSYS),
    };
    let commands = match result {
        Ok(commands) => commands,
        Err(error) => {
            if REJECTIONS.fetch_add(1, core::sync::atomic::Ordering::Relaxed) < 8 {
                let last = LAST_OPCODE.load(core::sync::atomic::Ordering::Relaxed);
                crate::serial_log!(
                    "rayleigh: pid {} command #{} (opcode {}) rejected: {:#x}",
                    pid,
                    last >> 16,
                    last & 0xffff,
                    error
                );
            }
            return Err(error);
        }
    };
    state.stats.submits += 1;
    state.stats.commands += commands;
    Ok(commands)
}

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------

fn display_acquire(
    state: &mut State,
    caller: Caller,
    request: &mut DisplayRequest,
) -> Result<(), u64> {
    if state.display_owner != 0 && state.display_owner != caller.pid {
        return Err(ERR_PERM);
    }
    // The scanout image lives in the owner's context; a new owner gets a new
    // image (the boot splash's image belongs to the kernel context).
    let stale = state
        .images
        .get(&state.display_image)
        .is_some_and(|image| image.owner != caller.pid);
    if stale {
        let handle = state.display_image;
        if let Some(image) = state.images.remove(&handle) {
            release_image(state, image);
        }
        state.display_image = 0;
        state.scanout_bound = false;
    }
    if state.display_image == 0 {
        let mut image = Image {
            owner: caller.pid,
            context: state.context_id(caller.pid),
            shared_with: 0,
            width: state.display_width,
            height: state.display_height,
            format: FORMAT_BGRA8,
            usage: USAGE_RENDER | USAGE_SAMPLED,
            stride: state.display_width * 4,
            resource: 0,
            surface: 0,
            view: 0,
            foreign_views: Vec::new(),
            scanout: true,
            backing: None,
            pixels: None,
        };
        if state.backend == BACKEND_VIRGL {
            virgl_create_image(
                state,
                caller.pid,
                &mut image,
                VFMT_B8G8R8A8_UNORM,
                BIND_RENDER_TARGET | BIND_SAMPLER_VIEW | BIND_SCANOUT,
            )?;
        } else {
            image.pixels = Some(soft::Surface::new(
                image.format,
                image.width,
                image.height,
            )?);
            image.scanout = false; // software frames are already top-down
        }
        let handle = state.handle();
        state.images.insert(handle, image);
        state.display_image = handle;
    }
    state.display_owner = caller.pid;
    request.image = state.display_image;
    request.width = state.display_width;
    request.height = state.display_height;
    Ok(())
}

/// Whether present issues a fenced no-op (waits for QEMU's ~10 ms fence timer).
const PRESENT_FENCE: bool = false;

fn display_present(state: &mut State, pid: u64) -> Result<(), u64> {
    if state.display_owner != pid || state.display_image == 0 {
        return Err(ERR_PERM);
    }
    let (width, height) = (state.display_width, state.display_height);
    match state.backend {
        BACKEND_VIRGL => {
            let resource = state
                .images
                .get(&state.display_image)
                .map(|i| i.resource)
                .unwrap_or(0);
            if !state.scanout_bound {
                vgpu::rl_set_scanout(resource, width, height).map_err(|_| ERR_FAULT)?;
                state.scanout_bound = true;
            }
            vgpu::rl_flush(
                resource,
                vgpu::VirtioGpuRect {
                    x: 0,
                    y: 0,
                    width,
                    height,
                },
            )
            .map_err(|_| ERR_FAULT)?;
            // A fenced no-op: QEMU only drives VirGL fence processing (and
            // with it timely GL flushing) when fences are outstanding.
            if PRESENT_FENCE {
                vgpu::rl_submit(state.context_id(pid), &[cmd0(0, 0, 0)], true)
                    .map_err(|_| ERR_FAULT)?;
            }
            // Frame telemetry (fps, Settings) counts GPU presents too.
            crate::gpu::note_frame_presented();
        }
        BACKEND_SOFTWARE => {
            let handle = state.display_image;
            let image = state.images.get_mut(&handle).ok_or(ERR_INVALID)?;
            if let Some(surface) = image.pixels.as_mut() {
                surface.present();
            }
            crate::gpu::note_frame_presented();
        }
        _ => return Err(ERR_NOSYS),
    }
    state.stats.presents += 1;
    Ok(())
}

// ---------------------------------------------------------------------------
// Syscall entry
// ---------------------------------------------------------------------------

static OP_CYCLES: [core::sync::atomic::AtomicU64; 12] =
    [const { core::sync::atomic::AtomicU64::new(0) }; 12];
static OP_COUNT: [core::sync::atomic::AtomicU64; 12] =
    [const { core::sync::atomic::AtomicU64::new(0) }; 12];
static LOCK_CYCLES: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0);
static LAST_REPORT: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0);

pub fn syscall(operation: u64, address: u64, length: u64) -> u64 {
    use core::sync::atomic::Ordering::Relaxed;
    let start = crate::scheduler::executor::read_tsc();
    let result = syscall_inner(operation, address, length, start);
    let end = crate::scheduler::executor::read_tsc();
    let slot = (operation as usize).min(11);
    OP_CYCLES[slot].fetch_add(end - start, Relaxed);
    OP_COUNT[slot].fetch_add(1, Relaxed);
    let now = crate::sleep::now_us();
    let last = LAST_REPORT.load(Relaxed);
    if now - last > 3_000_000
        && LAST_REPORT
            .compare_exchange(last, now, Relaxed, Relaxed)
            .is_ok()
    {
        let cpu = crate::scheduler::cycles_per_us().max(1);
        let report = |i: usize| {
            let n = OP_COUNT[i].swap(0, Relaxed);
            let c = OP_CYCLES[i].swap(0, Relaxed);
            (n, if n > 0 { c / n / cpu } else { 0 }, c / cpu / 1000)
        };
        let (sn, sa, st) = report(OP_SUBMIT as usize);
        let (pn, pa, pt) = report(OP_DISPLAY_PRESENT as usize);
        let (un, ua, ut) = report(OP_UPLOAD as usize);
        let lock = LOCK_CYCLES.swap(0, Relaxed) / cpu / 1000;
        crate::serial_log!(
            "rayleigh perf/3s: submit {}x avg {}us total {}ms | present {}x avg {}us total {}ms | upload {}x avg {}us total {}ms | lock wait {}ms",
            sn, sa, st, pn, pa, pt, un, ua, ut, lock
        );
    }
    result
}

fn syscall_inner(operation: u64, address: u64, length: u64, start: u64) -> u64 {
    let Some(caller) = usr::caller() else {
        return ERR_PERM;
    };
    if !crate::process::current_has_graphics() {
        return ERR_PERM;
    }
    let mut state = STATE.lock();
    LOCK_CYCLES.fetch_add(
        crate::scheduler::executor::read_tsc() - start,
        core::sync::atomic::Ordering::Relaxed,
    );
    if state.backend == BACKEND_NONE && operation != OP_QUERY {
        return ERR_NOSYS;
    }
    if operation != OP_QUERY && operation != OP_STATS {
        if let Err(error) = ensure_context(&mut state, caller.pid) {
            return error;
        }
    }
    let result: Result<u64, u64> = match operation {
        OP_QUERY => {
            let info = DeviceInfo {
                version: 1,
                backend: state.backend,
                display_width: state.display_width,
                display_height: state.display_height,
                max_image_dimension: MAX_IMAGE_DIMENSION,
                cpu_count: soft::worker_count() as u32,
                frames: state.stats.presents,
            };
            drop(state);
            return match usr::write_struct(address, &info) {
                Ok(()) => 0,
                Err(error) => error,
            };
        }
        OP_CREATE_IMAGE => {
            usr::read_struct::<ImageRequest>(address, length).and_then(|mut request| {
                create_image(&mut state, caller, &mut request)?;
                usr::write_struct(address, &request).map(|_| request.handle as u64)
            })
        }
        OP_CREATE_BUFFER => {
            usr::read_struct::<BufferRequest>(address, length).and_then(|mut request| {
                create_buffer(&mut state, caller, &mut request)?;
                usr::write_struct(address, &request).map(|_| request.handle as u64)
            })
        }
        OP_DESTROY => destroy(&mut state, caller.pid, address as u32).map(|_| 0),
        OP_DOWNLOAD => usr::read_struct::<UploadRequest>(address, length)
            .and_then(|request| download(&mut state, caller.pid, &request).map(|_| 0)),
        OP_UPLOAD => usr::read_struct::<UploadRequest>(address, length)
            .and_then(|request| upload(&mut state, caller.pid, &request).map(|_| 0)),
        OP_CREATE_SHADER => {
            usr::read_struct::<ShaderRequest>(address, length).and_then(|mut request| {
                create_shader(&mut state, caller, &mut request)?;
                usr::write_struct(address, &request).map(|_| request.handle as u64)
            })
        }
        OP_CREATE_PIPELINE => {
            usr::read_struct::<PipelineRequest>(address, length).and_then(|mut request| {
                create_pipeline(&mut state, caller, &mut request)?;
                usr::write_struct(address, &request).map(|_| request.handle as u64)
            })
        }
        OP_SUBMIT => usr::read_struct::<SubmitRequest>(address, length)
            .and_then(|request| submit(&mut state, caller.pid, &request)),
        OP_DISPLAY_ACQUIRE => {
            usr::read_struct::<DisplayRequest>(address, length).and_then(|mut request| {
                display_acquire(&mut state, caller, &mut request)?;
                usr::write_struct(address, &request).map(|_| request.image as u64)
            })
        }
        OP_DISPLAY_PRESENT => display_present(&mut state, caller.pid).map(|_| 0),
        OP_STATS => {
            let stats = state.stats;
            drop(state);
            return match usr::write_struct(address, &stats) {
                Ok(()) => 0,
                Err(error) => error,
            };
        }
        _ => Err(ERR_INVALID),
    };
    match result {
        Ok(value) => value,
        Err(error) => error,
    }
}

// ---------------------------------------------------------------------------
// Boot frame: proves the full GPU path (pipelines, SDF, blending, inline
// vertex streaming, scanout) before userspace starts.
// ---------------------------------------------------------------------------

fn vertex_2d(out: &mut Vec<u32>, x: f32, y: f32, u: f32, v: f32, color: u32, params: [f32; 4]) {
    // color is 0xAARRGGBB; the attribute is R8G8B8A8 in memory order.
    let rgba =
        ((color >> 16) & 0xff) | (color & 0xff00) | ((color & 0xff) << 16) | (color & 0xff00_0000);
    out.extend_from_slice(&[
        f(x),
        f(y),
        f(u),
        f(v),
        rgba,
        f(params[0]),
        f(params[1]),
        f(params[2]),
        f(params[3]),
    ]);
}

fn sdf_rect(
    out: &mut Vec<u32>,
    x: f32,
    y: f32,
    w: f32,
    h: f32,
    radius: f32,
    soft: f32,
    color: u32,
) {
    let pad = soft;
    let (x0, y0, x1, y1) = (x - pad, y - pad, x + w + pad, y + h + pad);
    let (cx, cy) = (x + w * 0.5, y + h * 0.5);
    let params = [w * 0.5, h * 0.5, radius, soft.max(1.0)];
    let corners = [(x0, y0), (x1, y0), (x1, y1), (x0, y0), (x1, y1), (x0, y1)];
    for (px, py) in corners {
        vertex_2d(out, px, py, px - cx, py - cy, color, params);
    }
}

fn boot_frame(state: &mut State) -> Result<(), u64> {
    let kernel = Caller {
        pid: 0,
        address_space: crate::objects::TypedHandle::from_raw_handle(
            crate::objects::EmuruHandle::new(0, 0, 0),
        ),
    };
    let mut display = DisplayRequest::default();
    display_acquire(state, kernel, &mut display)?;
    let mut pipeline = PipelineRequest {
        vertex_shader: SHADER_VS_2D,
        fragment_shader: SHADER_FS_SDF,
        stride: 36,
        attribute_count: 4,
        topology: TOPOLOGY_TRIANGLES,
        blend: BLEND_ALPHA,
        ..Default::default()
    };
    pipeline.attributes[0] = VertexAttribute {
        format: ATTR_FLOAT2,
        offset: 0,
    };
    pipeline.attributes[1] = VertexAttribute {
        format: ATTR_FLOAT2,
        offset: 8,
    };
    pipeline.attributes[2] = VertexAttribute {
        format: ATTR_UNORM8X4,
        offset: 16,
    };
    pipeline.attributes[3] = VertexAttribute {
        format: ATTR_FLOAT4,
        offset: 20,
    };
    create_pipeline(state, kernel, &mut pipeline)?;
    let (w, h) = (display.width as f32, display.height as f32);
    let mut vertices = Vec::new();
    // Quiet boot splash matching the wolf animation: charcoal field and a
    // single amber progress mark (no vendor logo).
    sdf_rect(&mut vertices, 0.0, 0.0, w, h, 0.0, 1.0, 0xff0b0d10);
    let bar_w = (w * 0.32).max(160.0);
    sdf_rect(
        &mut vertices,
        (w - bar_w) * 0.5,
        h * 0.62,
        bar_w,
        3.0,
        1.0,
        1.0,
        0xff636b73,
    );
    sdf_rect(
        &mut vertices,
        (w - bar_w) * 0.5,
        h * 0.62,
        bar_w * 0.62,
        3.0,
        1.0,
        1.0,
        0xffd8a657,
    );
    let count = (vertices.len() / 9) as u32;
    let mut words = alloc::vec![
        CMD_BEGIN_PASS | (9 << 16),
        display.image,
        0,
        PASS_CLEAR_COLOR,
        f(0.043),
        f(0.051),
        f(0.063),
        f(1.0),
        f(1.0),
        CMD_PIPELINE | (2 << 16),
        pipeline.handle,
    ];
    words.push(CMD_DRAW_INLINE | ((2 + vertices.len() as u32) << 16));
    words.push(count);
    words.extend_from_slice(&vertices);
    words.push(CMD_END_PASS | (1 << 16));
    translate_virgl(state, 0, &words)?;
    display_present(state, 0)?;
    // Hand the scanout back until a userspace compositor claims it.
    state.display_owner = 0;
    Ok(())
}

//! Capability-gated Basic Display service.
//!
//! The first backend targets the UEFI linear framebuffer and deliberately
//! exposes no raw video memory to userspace.  Ring-3 clients submit a compact,
//! versioned display list.  The kernel validates the complete list before
//! touching compositor state, renders into a software backbuffer, then copies
//! only damaged rectangles to scan-out.  A native GPU backend can implement
//! the same submit/present boundary later without changing the userspace ABI.

use crate::objects::{AuthorityRecord, DisplayObject, EmuruHandle, PolicyId};
use crate::sync::IrqSafeSpinlock;
use crate::FramebufferT;
use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec;
use alloc::vec::Vec;
use core::cmp::{max, min};
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU64, Ordering};
use fb_console::font::{FONT_COVERAGE, TERMINAL_FONT_HEIGHT, TERMINAL_FONT_WIDTH};

pub const DISPLAY_SUBMIT_OPERATION: u8 = 1;
pub const DISPLAY_SUBMIT_RIGHT: u64 = 1;

pub const DISPLAY_LIST_MAGIC: u32 = u32::from_le_bytes(*b"EMUI");
pub const DISPLAY_LIST_VERSION: u16 = 1;
pub const DISPLAY_HEADER_SIZE: usize = 16;
pub const DISPLAY_COMMAND_SIZE: usize = 40;
pub const MAX_DISPLAY_LIST_BYTES: usize = 64 * 1024;
pub const MAX_DISPLAY_COMMANDS: usize = 1400;

pub const OP_CLEAR: u16 = 1;
pub const OP_FILL_RECT: u16 = 2;
pub const OP_VERTICAL_GRADIENT: u16 = 3;
pub const OP_ROUNDED_RECT: u16 = 4;
pub const OP_STROKE_RECT: u16 = 5;
pub const OP_TEXT: u16 = 6;
pub const TEXT_TRANSPARENT: u16 = 1;

const MAX_DAMAGE_RECTS: usize = 48;
// Keep latency bounded. Display lists are small and stateful, so silently
// dropping them is incorrect; a depth of two provides producer/consumer
// overlap without allowing ambient animation to queue hundreds of milliseconds
// ahead of an interactive edit.
const PRESENT_QUEUE_CAPACITY: usize = 2;

fn blend_rgb(background: u32, foreground: u32, alpha: u32) -> u32 {
    let inverse = 255 - alpha;
    let mut output = 0u32;
    for shift in [0, 8, 16] {
        let back = (background >> shift) & 0xff;
        let front = (foreground >> shift) & 0xff;
        output |= ((back * inverse + front * alpha + 127) / 255) << shift;
    }
    output
}

fn gpu_glyph_color(foreground: u32, level: usize) -> u32 {
    // Transparent glyph commands do not name a background color. Shade their
    // coverage against the terminal's near-black presentation base; the full
    // software path below blends against the exact destination pixel.
    const ALPHA: [u32; 3] = [92, 174, 255];
    blend_rgb(0x080b10, foreground, ALPHA[level])
}

static DISPLAY: IrqSafeSpinlock<Option<SoftwareGpuBackend>> = IrqSafeSpinlock::new(None);
static PRESENT_QUEUE: crate::sync::Spinlock<VecDeque<QueuedFrame>> =
    crate::sync::Spinlock::new(VecDeque::new());
static PRESENT_BYTE_POOL: crate::sync::Spinlock<Vec<Vec<u8>>> =
    crate::sync::Spinlock::new(Vec::new());
static PRESENT_COMMAND_POOL: crate::sync::Spinlock<Vec<Vec<Command>>> =
    crate::sync::Spinlock::new(Vec::new());
static PRESENT_WORKER_STARTED: AtomicBool = AtomicBool::new(false);
static PRESENT_WORKER_CPU: AtomicU64 = AtomicU64::new(u64::MAX);
static SUBMITTED_FRAMES: AtomicU64 = AtomicU64::new(0);
static COMPLETED_FRAMES: AtomicU64 = AtomicU64::new(0);
static LAST_COMPLETED_FRAME_ID: AtomicU64 = AtomicU64::new(0);
static QUEUE_HIGH_WATER: AtomicU64 = AtomicU64::new(0);
static LAST_RENDER_CYCLES: AtomicU64 = AtomicU64::new(0);
static MAX_RENDER_CYCLES: AtomicU64 = AtomicU64::new(0);
static TOTAL_RENDER_CYCLES: AtomicU64 = AtomicU64::new(0);
static DISPLAY_LEASE_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());
static DISPLAY_LEASE_CONTEXT: AtomicU64 = AtomicU64::new(0);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DisplayInfo {
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pixel_format: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DisplayError {
    NotInitialized,
    InvalidList,
    UnsupportedVersion,
    TooLarge,
    UnknownCommand,
    InvalidGeometry,
    InvalidPayload,
    QueueFull,
}

#[derive(Clone, Copy, Default)]
struct Rect {
    x: usize,
    y: usize,
    w: usize,
    h: usize,
}

impl Rect {
    fn right(self) -> usize {
        self.x + self.w
    }

    fn bottom(self) -> usize {
        self.y + self.h
    }

    fn touches(self, other: Self) -> bool {
        self.x <= other.right()
            && other.x <= self.right()
            && self.y <= other.bottom()
            && other.y <= self.bottom()
    }

    fn union(self, other: Self) -> Self {
        let x = min(self.x, other.x);
        let y = min(self.y, other.y);
        let right = max(self.right(), other.right());
        let bottom = max(self.bottom(), other.bottom());
        Self {
            x,
            y,
            w: right - x,
            h: bottom - y,
        }
    }
}

struct SoftwareGpuBackend {
    object: DisplayObject,
    framebuffer: *mut u32,
    backbuffer: Vec<u32>,
    /// Set by presents that go straight to `scanout`.
    backbuffer_behind: bool,
    scanout: Vec<u32>,
    damage: [Rect; MAX_DAMAGE_RECTS],
    damage_count: usize,
    full_damage: bool,
    firmware_damage: [Rect; MAX_DAMAGE_RECTS],
    firmware_damage_count: usize,
    firmware_full_damage: bool,
    glyph_atlas: GlyphRunAtlas,
}

// The pointer names the one firmware framebuffer and is only accessed while
// DISPLAY is locked.
unsafe impl Send for SoftwareGpuBackend {}

#[derive(Clone, Copy, Default)]
struct GlyphRowRuns {
    starts: [u8; 8],
    lengths: [u8; 8],
    count: u8,
}

#[derive(Clone, Copy, Default)]
struct GlyphCoverageRow {
    levels: [GlyphRowRuns; 3],
}

struct GlyphRunAtlas {
    rows: Vec<Vec<[GlyphCoverageRow; TERMINAL_FONT_HEIGHT]>>,
}

impl GlyphRunAtlas {
    fn new() -> Self {
        let mut rows = Vec::new();
        rows.reserve_exact(FONT_COVERAGE.len());
        for (face, glyphs) in FONT_COVERAGE.iter().enumerate() {
            rows.push(vec![
                [GlyphCoverageRow::default(); TERMINAL_FONT_HEIGHT];
                256
            ]);
            for (glyph, bitmap) in glyphs.iter().enumerate() {
                for (row_index, encoded) in bitmap.iter().copied().enumerate() {
                    for level in 1..=3u32 {
                        let mut x = 0usize;
                        let mut run_count = 0usize;
                        while x < TERMINAL_FONT_WIDTH {
                            let coverage = (encoded >> ((15 - x) * 2)) & 3;
                            if coverage != level {
                                x += 1;
                                continue;
                            }
                            let start = x;
                            while x < TERMINAL_FONT_WIDTH
                                && ((encoded >> ((15 - x) * 2)) & 3) == level
                            {
                                x += 1;
                            }
                            let runs = &mut rows[face][glyph][row_index].levels[level as usize - 1];
                            runs.starts[run_count] = start as u8;
                            runs.lengths[run_count] = (x - start) as u8;
                            run_count += 1;
                        }
                        rows[face][glyph][row_index].levels[level as usize - 1].count =
                            run_count as u8;
                    }
                }
            }
        }
        Self { rows }
    }

    fn matches_font(&self) -> bool {
        for (face, glyphs) in FONT_COVERAGE.iter().enumerate() {
            for (glyph, bitmap) in glyphs.iter().enumerate() {
                for (row_index, expected) in bitmap.iter().copied().enumerate() {
                    let row = self.rows[face][glyph][row_index];
                    let mut reconstructed = 0u32;
                    for (level, runs) in row.levels.iter().enumerate() {
                        for run in 0..runs.count as usize {
                            for x in runs.starts[run]..runs.starts[run] + runs.lengths[run] {
                                reconstructed |= (level as u32 + 1) << ((15 - x) * 2);
                            }
                        }
                    }
                    if reconstructed != expected {
                        return false;
                    }
                }
            }
        }
        true
    }
}

#[derive(Clone, Copy)]
struct Command {
    opcode: u16,
    flags: u16,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    color0: u32,
    color1: u32,
    payload_offset: u32,
    payload_length: u32,
    radius: u16,
    scale: u8,
    font: u8,
}

struct QueuedFrame {
    frame_id: u32,
    bytes: Vec<u8>,
    commands: Vec<Command>,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct PresentationQueueStats {
    pub asynchronous: bool,
    pub queued: u64,
    pub high_water: u64,
    pub submitted: u64,
    pub completed: u64,
    pub last_completed_frame_id: u64,
    pub last_render_cycles: u64,
    pub max_render_cycles: u64,
    pub total_render_cycles: u64,
}

pub unsafe fn init(framebuffer: &FramebufferT) -> Result<(), &'static str> {
    if framebuffer.base_addr == 0
        || framebuffer.width == 0
        || framebuffer.height == 0
        || framebuffer.pixels_per_scanline < framebuffer.width
    {
        return Err("display: invalid firmware framebuffer");
    }
    let pixels = (framebuffer.width as usize)
        .checked_mul(framebuffer.height as usize)
        .ok_or("display: dimensions overflow")?;
    let mut backbuffer = Vec::new();
    backbuffer
        .try_reserve_exact(pixels)
        .map_err(|_| "display: backbuffer allocation failed")?;
    backbuffer.resize(pixels, 0);
    let mut scanout = Vec::new();
    scanout
        .try_reserve_exact(pixels)
        .map_err(|_| "display: scanout composition allocation failed")?;
    scanout.resize(pixels, 0);
    let glyph_atlas = GlyphRunAtlas::new();
    if !glyph_atlas.matches_font() {
        return Err("display: glyph atlas construction failed");
    }
    *DISPLAY.lock() = Some(SoftwareGpuBackend {
        object: DisplayObject::new(
            framebuffer.width,
            framebuffer.height,
            framebuffer.pixels_per_scanline,
            framebuffer.pixel_format,
        ),
        framebuffer: framebuffer.base_addr as *mut u32,
        backbuffer,
        backbuffer_behind: false,
        scanout,
        damage: [Rect::default(); MAX_DAMAGE_RECTS],
        damage_count: 0,
        full_damage: true,
        firmware_damage: [Rect::default(); MAX_DAMAGE_RECTS],
        firmware_damage_count: 0,
        firmware_full_damage: true,
        glyph_atlas,
    });
    crate::gpu::register_software_display(
        framebuffer.width,
        framebuffer.height,
        framebuffer.pixel_format,
    )?;
    crate::serial_log!(
        "basic display: {}x{} stride={} format={} damage compositor ready",
        framebuffer.width,
        framebuffer.height,
        framebuffer.pixels_per_scanline,
        framebuffer.pixel_format
    );
    Ok(())
}

pub fn info() -> Option<DisplayInfo> {
    let display = DISPLAY.lock();
    let display = display.as_ref()?;
    Some(DisplayInfo {
        width: display.object.width,
        height: display.object.height,
        stride: display.object.stride,
        pixel_format: display.object.pixel_format,
    })
}

fn lease_authority() -> &'static AuthorityRecord {
    let existing = DISPLAY_LEASE_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, crate::objects::TYPE_ID_DISPLAY_LEASE, 1);
    let policy = PolicyId::new(0x454d_5552_5544_4953).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match DISPLAY_LEASE_AUTHORITY.compare_exchange(
        core::ptr::null_mut(),
        leaked,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => unsafe { &*leaked },
        Err(winner) => {
            unsafe { drop(Box::from_raw(leaked)) };
            unsafe { &*winner }
        }
    }
}

/// Acquires the one presentation lease.  The holder is an explicit process
/// context; no ordinary process receives display authority during creation.
pub fn acquire_lease(context: u64) -> Result<&'static AuthorityRecord, &'static str> {
    if context == 0 || DISPLAY.lock().is_none() {
        return Err("display: invalid lease request");
    }
    DISPLAY_LEASE_CONTEXT
        .compare_exchange(0, context, Ordering::AcqRel, Ordering::Acquire)
        .map_err(|_| "display: output already leased")?;
    Ok(lease_authority())
}

/// Releases a lease only when the closing capability names its exact holder.
/// Revocation advances the authority epoch before another compositor can bind.
pub fn release_lease(context: u64) {
    if DISPLAY_LEASE_CONTEXT
        .compare_exchange(context, 0, Ordering::AcqRel, Ordering::Acquire)
        .is_ok()
    {
        let _ = lease_authority().revoke_all();
    }
}

pub fn lease_holder() -> Option<u64> {
    match DISPLAY_LEASE_CONTEXT.load(Ordering::Acquire) {
        0 => None,
        context => Some(context),
    }
}

pub fn submit(bytes: &[u8]) -> Result<u64, DisplayError> {
    if DISPLAY.lock().is_none() {
        return Err(DisplayError::NotInitialized);
    }
    let mut commands = PRESENT_COMMAND_POOL.lock().pop().unwrap_or_else(Vec::new);
    let frame_id = match validate_list(bytes, &mut commands) {
        Ok(frame_id) => frame_id,
        Err(error) => {
            recycle_commands(commands);
            return Err(error);
        }
    };
    if ensure_present_worker() {
        let mut queue = PRESENT_QUEUE.lock();
        if queue.len() == PRESENT_QUEUE_CAPACITY {
            recycle_commands(commands);
            return Err(DisplayError::QueueFull);
        }
        let wake_worker = queue.is_empty();
        let mut owned = PRESENT_BYTE_POOL.lock().pop().unwrap_or_else(Vec::new);
        owned.clear();
        if let Err(_) = owned.try_reserve_exact(bytes.len()) {
            recycle_commands(commands);
            recycle_bytes(owned);
            return Err(DisplayError::TooLarge);
        }
        owned.extend_from_slice(bytes);
        queue.push_back(QueuedFrame {
            frame_id,
            bytes: owned,
            commands,
        });
        let depth = queue.len() as u64;
        drop(queue);
        SUBMITTED_FRAMES.fetch_add(1, Ordering::AcqRel);
        crate::trace::glyph_frame_queued(frame_id as u64);
        QUEUE_HIGH_WATER.fetch_max(depth, Ordering::AcqRel);
        let target = PRESENT_WORKER_CPU.load(Ordering::Acquire) as usize;
        // One pending frame already guarantees that the worker has been
        // notified. Avoid an APIC round trip for every additional submission.
        if wake_worker && target < crate::scheduler::percpu::MAX_CPUS {
            unsafe {
                crate::interrupts::apic::send_fixed_ipi(
                    crate::scheduler::percpu::get_apic_id(target) as u8,
                    129,
                );
            }
        }
        return Ok(frame_id as u64);
    }

    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::CompositorBegin,
        crate::trace::Event::CompositorEnd,
        frame_id as u64,
    );
    render_validated_frame(frame_id, &commands, bytes);
    recycle_commands(commands);
    SUBMITTED_FRAMES.fetch_add(1, Ordering::AcqRel);
    COMPLETED_FRAMES.fetch_add(1, Ordering::AcqRel);
    crate::trace::glyph_frame_queued(frame_id as u64);
    crate::trace::frame_visible(frame_id as u64);
    LAST_COMPLETED_FRAME_ID.store(frame_id as u64, Ordering::Release);
    Ok(frame_id as u64)
}

/// Wakes the CPU that owns deferred presentation. Surface syscalls enqueue
/// only object state; the compositor consumes pixels outside syscall context.
pub fn wake_deferred_presenter() {
    if !ensure_present_worker() {
        return;
    }
    let target = PRESENT_WORKER_CPU.load(Ordering::Acquire) as usize;
    if target < crate::scheduler::percpu::MAX_CPUS {
        unsafe {
            crate::interrupts::apic::send_fixed_ipi(
                crate::scheduler::percpu::get_apic_id(target) as u8,
                129,
            );
        }
    }
}

pub fn deferred_presenter_cpu() -> Option<usize> {
    let cpu = PRESENT_WORKER_CPU.load(Ordering::Acquire) as usize;
    (PRESENT_WORKER_STARTED.load(Ordering::Acquire) && cpu < crate::scheduler::percpu::MAX_CPUS)
        .then_some(cpu)
}

/// Compositor-only surface consumption. Pixels come from a pinned shared
/// object, never from a userspace virtual address, and only the validated
/// damage rectangle is copied into the kernel-owned backbuffer.
pub fn recompose_scene(x: i32, y: i32, width: u32, height: u32) -> Result<(), &'static str> {
    let mut guard = DISPLAY.lock();
    let display = guard.as_mut().ok_or("display: unavailable")?;
    let rect = display
        .clip_rect(x, y, width, height)
        .ok_or("display: scene damage is outside output")?;
    display.sync_backbuffer();
    display.damage(rect);
    display.present();
    crate::gpu::note_frame_presented();
    Ok(())
}

fn render_validated_frame(frame_id: u32, commands: &[Command], bytes: &[u8]) {
    let mut guard = DISPLAY.lock();
    let Some(display) = guard.as_mut() else {
        return;
    };
    if !crate::gpu::has_visible_surfaces() {
        if let Some(fills) = display.gpu_fills(commands, bytes) {
            if crate::driver::virtio_gpu::render_fills(&fills).is_ok_and(|used| used) {
                crate::gpu::note_frame_presented();
                let _ = frame_id;
                return;
            }
        }
    }
    display.sync_backbuffer();
    for command in commands.iter().copied() {
        display.execute(command, bytes);
    }
    display.present();
    crate::gpu::note_frame_presented();
    let _ = frame_id;
}

fn ensure_present_worker() -> bool {
    if PRESENT_WORKER_STARTED.load(Ordering::Acquire) {
        return true;
    }
    let target = (1..crate::scheduler::percpu::MAX_CPUS)
        .find(|cpu| crate::scheduler::percpu::is_cpu_online(*cpu));
    let Some(target) = target else {
        return false;
    };
    if PRESENT_WORKER_STARTED
        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
        .is_ok()
    {
        PRESENT_WORKER_CPU.store(target as u64, Ordering::Release);
    }
    true
}

/// Executes one queued presentation on its owner AP. Called only by the
/// kernel deferred-work loop, never by a userspace syscall.
pub fn run_present_worker_once(cpu: usize) -> bool {
    if PRESENT_WORKER_CPU.load(Ordering::Acquire) != cpu as u64 {
        return false;
    }
    let (frame, stale) = {
        let mut queue = PRESENT_QUEUE.lock();
        let Some(mut newest) = queue.pop_front() else {
            return false;
        };
        // A compositor backlog contains obsolete snapshots. Rendering every
        // one makes fresh keyboard input wait behind work that can no longer
        // be visible. Keep the newest frame and recycle the superseded ones
        // after releasing the queue lock (pool locks are acquired elsewhere
        // before this queue, so recycling under the queue would invert order).
        let mut stale = Vec::new();
        while let Some(frame) = queue.pop_front() {
            stale.push(core::mem::replace(&mut newest, frame));
        }
        (newest, stale)
    };
    for dropped in stale {
        recycle_commands(dropped.commands);
        recycle_bytes(dropped.bytes);
    }
    let _trace = crate::trace::PairGuard::new(
        crate::trace::Event::CompositorBegin,
        crate::trace::Event::CompositorEnd,
        frame.frame_id as u64,
    );
    let started = crate::scheduler::executor::read_tsc();
    render_validated_frame(frame.frame_id, &frame.commands, &frame.bytes);
    let elapsed = crate::scheduler::executor::read_tsc().saturating_sub(started);
    LAST_RENDER_CYCLES.store(elapsed, Ordering::Release);
    MAX_RENDER_CYCLES.fetch_max(elapsed, Ordering::AcqRel);
    TOTAL_RENDER_CYCLES.fetch_add(elapsed, Ordering::AcqRel);
    LAST_COMPLETED_FRAME_ID.store(frame.frame_id as u64, Ordering::Release);
    COMPLETED_FRAMES.fetch_add(1, Ordering::AcqRel);
    crate::trace::frame_visible(frame.frame_id as u64);
    recycle_commands(frame.commands);
    recycle_bytes(frame.bytes);
    true
}

pub fn presentation_work_pending(cpu: usize) -> bool {
    PRESENT_WORKER_CPU.load(Ordering::Acquire) == cpu as u64 && !PRESENT_QUEUE.lock().is_empty()
}

pub fn presentation_queue_stats() -> PresentationQueueStats {
    PresentationQueueStats {
        asynchronous: PRESENT_WORKER_STARTED.load(Ordering::Acquire),
        queued: PRESENT_QUEUE.lock().len() as u64,
        high_water: QUEUE_HIGH_WATER.load(Ordering::Acquire),
        submitted: SUBMITTED_FRAMES.load(Ordering::Acquire),
        completed: COMPLETED_FRAMES.load(Ordering::Acquire),
        last_completed_frame_id: LAST_COMPLETED_FRAME_ID.load(Ordering::Acquire),
        last_render_cycles: LAST_RENDER_CYCLES.load(Ordering::Acquire),
        max_render_cycles: MAX_RENDER_CYCLES.load(Ordering::Acquire),
        total_render_cycles: TOTAL_RENDER_CYCLES.load(Ordering::Acquire),
    }
}

pub fn wait_for_frame(frame_id: u64, timeout_us: u64) -> bool {
    let deadline = crate::scheduler::executor::read_tsc()
        .saturating_add(timeout_us.saturating_mul(crate::scheduler::cycles_per_us()));
    while crate::scheduler::executor::read_tsc() < deadline {
        if LAST_COMPLETED_FRAME_ID.load(Ordering::Acquire) >= frame_id {
            return true;
        }
        if PRESENT_WORKER_STARTED.load(Ordering::Acquire) {
            unsafe { core::arch::asm!("sti", "hlt", options(nomem, nostack)) };
        } else {
            core::hint::spin_loop();
        }
    }
    false
}

pub fn wait_for_completion(minimum_completed: u64, timeout_us: u64) -> bool {
    let deadline = crate::scheduler::executor::read_tsc()
        .saturating_add(timeout_us.saturating_mul(crate::scheduler::cycles_per_us()));
    while crate::scheduler::executor::read_tsc() < deadline {
        if COMPLETED_FRAMES.load(Ordering::Acquire) >= minimum_completed {
            return true;
        }
        if PRESENT_WORKER_STARTED.load(Ordering::Acquire) {
            unsafe { core::arch::asm!("sti", "hlt", options(nomem, nostack)) };
        } else {
            core::hint::spin_loop();
        }
    }
    false
}

fn recycle_bytes(mut bytes: Vec<u8>) {
    bytes.clear();
    let mut pool = PRESENT_BYTE_POOL.lock();
    if pool.len() < PRESENT_QUEUE_CAPACITY + 1 {
        pool.push(bytes);
    }
}

fn recycle_commands(mut commands: Vec<Command>) {
    commands.clear();
    let mut pool = PRESENT_COMMAND_POOL.lock();
    if pool.len() < PRESENT_QUEUE_CAPACITY + 1 {
        pool.push(commands);
    }
}

fn validate_list(bytes: &[u8], commands: &mut Vec<Command>) -> Result<u32, DisplayError> {
    commands.clear();
    if bytes.len() < DISPLAY_HEADER_SIZE {
        return Err(DisplayError::InvalidList);
    }
    if bytes.len() > MAX_DISPLAY_LIST_BYTES {
        return Err(DisplayError::TooLarge);
    }
    if read_u32(bytes, 0)? != DISPLAY_LIST_MAGIC {
        return Err(DisplayError::InvalidList);
    }
    if read_u16(bytes, 4)? != DISPLAY_LIST_VERSION {
        return Err(DisplayError::UnsupportedVersion);
    }
    let count = read_u16(bytes, 6)? as usize;
    let total = read_u32(bytes, 8)? as usize;
    let frame_id = read_u32(bytes, 12)?;
    if count == 0 || count > MAX_DISPLAY_COMMANDS || total != bytes.len() {
        return Err(DisplayError::InvalidList);
    }
    let command_end = DISPLAY_HEADER_SIZE
        .checked_add(
            count
                .checked_mul(DISPLAY_COMMAND_SIZE)
                .ok_or(DisplayError::InvalidList)?,
        )
        .ok_or(DisplayError::InvalidList)?;
    if command_end > bytes.len() {
        return Err(DisplayError::InvalidList);
    }

    commands
        .try_reserve_exact(count)
        .map_err(|_| DisplayError::TooLarge)?;
    for index in 0..count {
        let base = DISPLAY_HEADER_SIZE + index * DISPLAY_COMMAND_SIZE;
        let command = Command {
            opcode: read_u16(bytes, base)?,
            flags: read_u16(bytes, base + 2)?,
            x: read_i32(bytes, base + 4)?,
            y: read_i32(bytes, base + 8)?,
            w: read_u32(bytes, base + 12)?,
            h: read_u32(bytes, base + 16)?,
            color0: read_u32(bytes, base + 20)? & 0x00ff_ffff,
            color1: read_u32(bytes, base + 24)? & 0x00ff_ffff,
            payload_offset: read_u32(bytes, base + 28)?,
            payload_length: read_u32(bytes, base + 32)?,
            radius: read_u16(bytes, base + 36)?,
            scale: *bytes.get(base + 38).ok_or(DisplayError::InvalidList)?,
            font: *bytes.get(base + 39).ok_or(DisplayError::InvalidList)?,
        };
        match command.opcode {
            OP_CLEAR => {
                if index != 0 || command.payload_length != 0 {
                    return Err(DisplayError::InvalidList);
                }
            }
            OP_FILL_RECT | OP_VERTICAL_GRADIENT | OP_ROUNDED_RECT | OP_STROKE_RECT => {
                validate_geometry(command)?;
                if command.payload_length != 0 {
                    return Err(DisplayError::InvalidPayload);
                }
            }
            OP_TEXT => {
                if command.scale == 0
                    || command.scale > 4
                    || command.font > 2
                    || command.payload_length == 0
                {
                    return Err(DisplayError::InvalidPayload);
                }
                let start = command.payload_offset as usize;
                let end = start
                    .checked_add(command.payload_length as usize)
                    .ok_or(DisplayError::InvalidPayload)?;
                if start < command_end || end > bytes.len() {
                    return Err(DisplayError::InvalidPayload);
                }
            }
            _ => return Err(DisplayError::UnknownCommand),
        }
        commands.push(command);
    }
    Ok(frame_id)
}

fn validate_geometry(command: Command) -> Result<(), DisplayError> {
    if command.w == 0 || command.h == 0 || command.w > 32_768 || command.h > 32_768 {
        return Err(DisplayError::InvalidGeometry);
    }
    command
        .x
        .checked_add(command.w as i32)
        .ok_or(DisplayError::InvalidGeometry)?;
    command
        .y
        .checked_add(command.h as i32)
        .ok_or(DisplayError::InvalidGeometry)?;
    Ok(())
}

fn read_u16(bytes: &[u8], offset: usize) -> Result<u16, DisplayError> {
    let raw = bytes
        .get(offset..offset + 2)
        .ok_or(DisplayError::InvalidList)?;
    Ok(u16::from_le_bytes([raw[0], raw[1]]))
}

fn read_u32(bytes: &[u8], offset: usize) -> Result<u32, DisplayError> {
    let raw = bytes
        .get(offset..offset + 4)
        .ok_or(DisplayError::InvalidList)?;
    Ok(u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]))
}

fn read_i32(bytes: &[u8], offset: usize) -> Result<i32, DisplayError> {
    Ok(read_u32(bytes, offset)? as i32)
}

impl SoftwareGpuBackend {
    fn gpu_fills(
        &self,
        commands: &[Command],
        bytes: &[u8],
    ) -> Option<Vec<crate::driver::virtio_gpu::VirtioGpuFill>> {
        use crate::driver::virtio_gpu::{VirtioGpuFill, VirtioGpuRect};
        const MAX_GPU_FILLS: usize = 32_768;
        let mut fills = Vec::new();
        let mut push = |x: i32, y: i32, w: u32, h: u32, color: u32| -> Option<()> {
            let rect = self.clip_rect(x, y, w, h)?;
            if fills.len() == MAX_GPU_FILLS {
                return None;
            }
            fills.push(VirtioGpuFill {
                rect: VirtioGpuRect {
                    x: rect.x as u32,
                    y: rect.y as u32,
                    width: rect.w as u32,
                    height: rect.h as u32,
                },
                color,
            });
            Some(())
        };
        for command in commands.iter().copied() {
            match command.opcode {
                OP_CLEAR => push(0, 0, self.object.width, self.object.height, command.color0)?,
                OP_FILL_RECT => push(command.x, command.y, command.w, command.h, command.color0)?,
                OP_VERTICAL_GRADIENT => {
                    let rect = self.clip_rect(command.x, command.y, command.w, command.h)?;
                    let denominator = max(1, command.h.saturating_sub(1)) as i64;
                    // RGB444 is the resident VirGL palette's effective color
                    // precision, so thousands of one-pixel BLITs add latency
                    // without adding visible shades. Emit at most 64 bands.
                    let band_height = max(1, (rect.h + 63) / 64);
                    let mut row = rect.y;
                    while row < rect.bottom() {
                        let end = min(rect.bottom(), row + band_height);
                        let sample = row + (end - row) / 2;
                        let source_y = (sample as i64 - command.y as i64)
                            .clamp(0, command.h.saturating_sub(1) as i64);
                        push(
                            rect.x as i32,
                            row as i32,
                            rect.w as u32,
                            (end - row) as u32,
                            lerp_color(command.color0, command.color1, source_y, denominator),
                        )?;
                        row = end;
                    }
                }
                OP_ROUNDED_RECT => {
                    let rect = self.clip_rect(command.x, command.y, command.w, command.h)?;
                    let radius = min(
                        command.radius as usize,
                        min(command.w as usize, command.h as usize) / 2,
                    );
                    if radius == 0 {
                        push(command.x, command.y, command.w, command.h, command.color0)?;
                    } else {
                        let radius_sq = (radius * radius) as i64;
                        for py in rect.y..rect.bottom() {
                            let mut first = None;
                            let mut last = 0usize;
                            for px in rect.x..rect.right() {
                                let local_x = px as i64 - command.x as i64;
                                let local_y = py as i64 - command.y as i64;
                                let corner_x = if local_x < radius as i64 {
                                    radius as i64 - 1
                                } else if local_x >= command.w as i64 - radius as i64 {
                                    command.w as i64 - radius as i64
                                } else {
                                    local_x
                                };
                                let corner_y = if local_y < radius as i64 {
                                    radius as i64 - 1
                                } else if local_y >= command.h as i64 - radius as i64 {
                                    command.h as i64 - radius as i64
                                } else {
                                    local_y
                                };
                                let dx = local_x - corner_x;
                                let dy = local_y - corner_y;
                                if dx == 0 || dy == 0 || dx * dx + dy * dy <= radius_sq {
                                    first.get_or_insert(px);
                                    last = px + 1;
                                }
                            }
                            if let Some(first) = first {
                                push(
                                    first as i32,
                                    py as i32,
                                    (last - first) as u32,
                                    1,
                                    command.color0,
                                )?;
                            }
                        }
                    }
                }
                OP_STROKE_RECT => {
                    let thickness =
                        min(max(1, command.scale as u32), min(command.w, command.h) / 2);
                    push(command.x, command.y, command.w, thickness, command.color0)?;
                    push(
                        command.x,
                        command.y + command.h as i32 - thickness as i32,
                        command.w,
                        thickness,
                        command.color0,
                    )?;
                    push(command.x, command.y, thickness, command.h, command.color0)?;
                    push(
                        command.x + command.w as i32 - thickness as i32,
                        command.y,
                        thickness,
                        command.h,
                        command.color0,
                    )?;
                }
                OP_TEXT => {
                    let start = command.payload_offset as usize;
                    let text = &bytes[start..start + command.payload_length as usize];
                    let scale = command.scale as usize;
                    let char_w = TERMINAL_FONT_WIDTH * scale;
                    let char_h = TERMINAL_FONT_HEIGHT * scale;
                    let origin_x = command.x;
                    let mut cursor_x = command.x;
                    let mut cursor_y = command.y;
                    for &byte in text {
                        if byte == b'\n' {
                            cursor_x = origin_x;
                            cursor_y += char_h as i32 + scale as i32 * 2;
                            continue;
                        }
                        if command.flags & TEXT_TRANSPARENT == 0 {
                            push(
                                cursor_x,
                                cursor_y,
                                char_w as u32,
                                char_h as u32,
                                command.color1,
                            )?;
                        }
                        for source_y in 0..TERMINAL_FONT_HEIGHT {
                            let row = self.glyph_atlas.rows[command.font as usize][byte as usize]
                                [source_y];
                            for level in 0..3 {
                                let runs = row.levels[level];
                                for run in 0..runs.count as usize {
                                    let x = cursor_x + runs.starts[run] as i32 * scale as i32;
                                    let width = runs.lengths[run] as usize * scale;
                                    push(
                                        x,
                                        cursor_y + (source_y * scale) as i32,
                                        width as u32,
                                        scale as u32,
                                        gpu_glyph_color(command.color0, level),
                                    )?;
                                }
                            }
                        }
                        cursor_x += char_w as i32;
                    }
                }
                _ => return None,
            }
        }
        Some(fills)
    }

    fn execute(&mut self, command: Command, bytes: &[u8]) {
        match command.opcode {
            OP_CLEAR => self.clear(command.color0),
            OP_FILL_RECT => {
                self.fill_rect(command.x, command.y, command.w, command.h, command.color0)
            }
            OP_VERTICAL_GRADIENT => self.vertical_gradient(
                command.x,
                command.y,
                command.w,
                command.h,
                command.color0,
                command.color1,
            ),
            OP_ROUNDED_RECT => self.rounded_rect(
                command.x,
                command.y,
                command.w,
                command.h,
                command.radius as usize,
                command.color0,
            ),
            OP_STROKE_RECT => self.stroke_rect(
                command.x,
                command.y,
                command.w,
                command.h,
                max(1, command.scale as usize),
                command.color0,
            ),
            OP_TEXT => {
                let start = command.payload_offset as usize;
                let end = start + command.payload_length as usize;
                self.text(
                    command.x,
                    command.y,
                    &bytes[start..end],
                    command.scale as usize,
                    command.color0,
                    command.color1,
                    command.flags & TEXT_TRANSPARENT != 0,
                    command.font,
                );
            }
            _ => unreachable!(),
        }
    }

    fn dimensions(&self) -> (usize, usize) {
        (self.object.width as usize, self.object.height as usize)
    }

    fn clip_rect(&self, x: i32, y: i32, w: u32, h: u32) -> Option<Rect> {
        let (screen_w, screen_h) = self.dimensions();
        let left = max(0i64, x as i64) as usize;
        let top = max(0i64, y as i64) as usize;
        let right = min(screen_w as i64, x as i64 + w as i64).max(0) as usize;
        let bottom = min(screen_h as i64, y as i64 + h as i64).max(0) as usize;
        (right > left && bottom > top).then_some(Rect {
            x: left,
            y: top,
            w: right - left,
            h: bottom - top,
        })
    }

    fn append_damage(
        rect: Rect,
        damage: &mut [Rect; MAX_DAMAGE_RECTS],
        damage_count: &mut usize,
        full_damage: &mut bool,
    ) {
        if *full_damage {
            return;
        }
        for index in 0..*damage_count {
            if damage[index].touches(rect) {
                damage[index] = damage[index].union(rect);
                return;
            }
        }
        if *damage_count == MAX_DAMAGE_RECTS {
            *full_damage = true;
            *damage_count = 0;
            return;
        }
        damage[*damage_count] = rect;
        *damage_count += 1;
    }

    fn scanout_damage(&mut self, rect: Rect) {
        Self::append_damage(
            rect,
            &mut self.damage,
            &mut self.damage_count,
            &mut self.full_damage,
        );
    }

    fn damage(&mut self, rect: Rect) {
        self.scanout_damage(rect);
        Self::append_damage(
            rect,
            &mut self.firmware_damage,
            &mut self.firmware_damage_count,
            &mut self.firmware_full_damage,
        );
    }

    fn clear(&mut self, color: u32) {
        let accelerated = crate::driver::svga::ready() && !crate::gpu::has_visible_surfaces();
        if accelerated {
            self.flush_firmware_damage();
        }
        self.backbuffer.fill(color);
        self.full_damage = true;
        self.damage_count = 0;
        if accelerated
            && crate::driver::svga::fill_rect(0, 0, self.object.width, self.object.height, color)
        {
            self.firmware_full_damage = false;
            self.firmware_damage_count = 0;
        } else {
            self.firmware_full_damage = true;
            self.firmware_damage_count = 0;
        }
    }

    fn fill_rect(&mut self, x: i32, y: i32, w: u32, h: u32, color: u32) {
        let Some(rect) = self.clip_rect(x, y, w, h) else {
            return;
        };
        let accelerated = crate::driver::svga::ready() && !crate::gpu::has_visible_surfaces();
        if accelerated {
            // Preserve display-list ordering: pending CPU glyphs reach VRAM
            // before a later device fill is allowed to overlap them.
            self.flush_firmware_damage();
        }
        let screen_w = self.object.width as usize;
        for row in rect.y..rect.bottom() {
            self.backbuffer[row * screen_w + rect.x..row * screen_w + rect.right()].fill(color);
        }
        if accelerated
            && crate::driver::svga::fill_rect(
                rect.x as u32,
                rect.y as u32,
                rect.w as u32,
                rect.h as u32,
                color,
            )
        {
            self.scanout_damage(rect);
        } else {
            self.damage(rect);
        }
    }

    fn vertical_gradient(&mut self, x: i32, y: i32, w: u32, h: u32, top: u32, bottom: u32) {
        let Some(rect) = self.clip_rect(x, y, w, h) else {
            return;
        };
        let screen_w = self.object.width as usize;
        let denominator = max(1, h.saturating_sub(1)) as i64;
        for row in rect.y..rect.bottom() {
            let source_y = (row as i64 - y as i64).clamp(0, h.saturating_sub(1) as i64);
            let color = lerp_color(top, bottom, source_y, denominator);
            self.backbuffer[row * screen_w + rect.x..row * screen_w + rect.right()].fill(color);
        }
        self.damage(rect);
    }

    fn rounded_rect(&mut self, x: i32, y: i32, w: u32, h: u32, radius: usize, color: u32) {
        let Some(rect) = self.clip_rect(x, y, w, h) else {
            return;
        };
        let screen_w = self.object.width as usize;
        let radius = min(radius, min(w as usize, h as usize) / 2);
        if radius == 0 {
            self.fill_rect(x, y, w, h, color);
            return;
        }
        let radius_sq = (radius * radius) as i64;
        for py in rect.y..rect.bottom() {
            for px in rect.x..rect.right() {
                let local_x = px as i64 - x as i64;
                let local_y = py as i64 - y as i64;
                let corner_x = if local_x < radius as i64 {
                    radius as i64 - 1
                } else if local_x >= w as i64 - radius as i64 {
                    w as i64 - radius as i64
                } else {
                    local_x
                };
                let corner_y = if local_y < radius as i64 {
                    radius as i64 - 1
                } else if local_y >= h as i64 - radius as i64 {
                    h as i64 - radius as i64
                } else {
                    local_y
                };
                let dx = local_x - corner_x;
                let dy = local_y - corner_y;
                if dx == 0 || dy == 0 || dx * dx + dy * dy <= radius_sq {
                    self.backbuffer[py * screen_w + px] = color;
                }
            }
        }
        self.damage(rect);
    }

    fn stroke_rect(&mut self, x: i32, y: i32, w: u32, h: u32, thickness: usize, color: u32) {
        let thickness = min(thickness as u32, min(w, h) / 2).max(1);
        self.fill_rect(x, y, w, thickness, color);
        self.fill_rect(x, y + h as i32 - thickness as i32, w, thickness, color);
        self.fill_rect(x, y, thickness, h, color);
        self.fill_rect(x + w as i32 - thickness as i32, y, thickness, h, color);
    }

    fn text(
        &mut self,
        x: i32,
        y: i32,
        text: &[u8],
        scale: usize,
        foreground: u32,
        background: u32,
        transparent: bool,
        font: u8,
    ) {
        let char_w = TERMINAL_FONT_WIDTH * scale;
        let char_h = TERMINAL_FONT_HEIGHT * scale;
        let mut cursor_x = x;
        let mut cursor_y = y;
        let origin_x = x;
        let screen_w = self.object.width as usize;
        let screen_h = self.object.height as usize;
        for &byte in text {
            if byte == b'\n' {
                cursor_x = origin_x;
                cursor_y += char_h as i32 + scale as i32 * 2;
                continue;
            }
            for source_y in 0..TERMINAL_FONT_HEIGHT {
                let row = self.glyph_atlas.rows[font as usize][byte as usize][source_y];
                for sy in 0..scale {
                    let py = cursor_y + (source_y * scale + sy) as i32;
                    if py < 0 || py >= screen_h as i32 {
                        continue;
                    }
                    let row_start = py as usize * screen_w;
                    if !transparent {
                        let left = cursor_x.max(0) as usize;
                        let right = (cursor_x + char_w as i32).min(screen_w as i32).max(0) as usize;
                        if left < right {
                            self.backbuffer[row_start + left..row_start + right].fill(background);
                        }
                    }
                    for level in 0..3 {
                        let runs = row.levels[level];
                        let alpha = [92u32, 174, 255][level];
                        for run in 0..runs.count as usize {
                            let start = cursor_x + runs.starts[run] as i32 * scale as i32;
                            let end = start + runs.lengths[run] as i32 * scale as i32;
                            let left = start.max(0) as usize;
                            let right = end.min(screen_w as i32).max(0) as usize;
                            if left < right {
                                for pixel in
                                    &mut self.backbuffer[row_start + left..row_start + right]
                                {
                                    *pixel = blend_rgb(*pixel, foreground, alpha);
                                }
                            }
                        }
                    }
                }
            }
            cursor_x += char_w as i32;
        }
        let lines = 1 + text.iter().filter(|byte| **byte == b'\n').count();
        let longest = text
            .split(|byte| *byte == b'\n')
            .map(|line| line.len())
            .max()
            .unwrap_or(0);
        if let Some(rect) = self.clip_rect(
            x,
            y,
            (longest * char_w) as u32,
            (lines * (char_h + scale * 2)) as u32,
        ) {
            self.damage(rect);
        }
    }

    fn present(&mut self) {
        let (width, height) = self.dimensions();
        if self.full_damage {
            self.compose_rect(Rect {
                x: 0,
                y: 0,
                w: width,
                h: height,
            });
        } else {
            for index in 0..self.damage_count {
                self.compose_rect(self.damage[index]);
            }
        }
        let mut hardware_damage =
            [crate::driver::virtio_gpu::VirtioGpuRect::EMPTY; MAX_DAMAGE_RECTS];
        let hardware_damage_count = if self.full_damage {
            let rect = Rect {
                x: 0,
                y: 0,
                w: width,
                h: height,
            };
            hardware_damage[0] = Self::virtio_rect(rect);
            1
        } else {
            for index in 0..self.damage_count {
                let rect = self.damage[index];
                hardware_damage[index] = Self::virtio_rect(rect);
            }
            self.damage_count
        };
        let mut hardware_presented = false;
        if hardware_damage_count != 0 {
            let result = crate::driver::virtio_gpu::present_regions(
                &self.scanout,
                width,
                height,
                width,
                &hardware_damage[..hardware_damage_count],
            );
            match result {
                Ok(used) => hardware_presented = used,
                Err(error) => {
                    if error != crate::driver::virtio_gpu::VirtioGpuError::PresentationFaulted {
                        crate::serial_log!(
                            "virtio-gpu: presentation disabled after backend error {:?}; firmware scanout remains active",
                            error
                        );
                    }
                }
            }
        }
        if hardware_presented {
            // VirtIO owns the active scanout. Copying the same damage into the
            // boot-services framebuffer is an otherwise invisible third pixel
            // pass (8 MiB for a 1080p full frame), especially expensive under
            // cross-architecture emulation. Preserve firmware only as failure
            // fallback.
            self.firmware_damage_count = 0;
            self.firmware_full_damage = false;
        } else {
            self.flush_firmware_damage();
        }
        self.damage_count = 0;
        self.full_damage = false;
    }

    /// Brings the backbuffer up to date before something draws over part of it.
    fn sync_backbuffer(&mut self) {
        if self.backbuffer_behind {
            self.backbuffer.copy_from_slice(&self.scanout);
            self.backbuffer_behind = false;
        }
    }

    fn compose_rect(&mut self, rect: Rect) {
        let width = self.object.width as usize;
        for row in rect.y..rect.bottom() {
            let start = row * width + rect.x;
            let end = start + rect.w;
            self.scanout[start..end].copy_from_slice(&self.backbuffer[start..end]);
        }
        crate::gpu::composite_scene_region(
            &mut self.scanout,
            width,
            self.object.height as usize,
            rect.x,
            rect.y,
            rect.w,
            rect.h,
        );
    }

    fn flush_firmware_damage(&mut self) {
        if self.firmware_full_damage {
            let (width, height) = self.dimensions();
            self.copy_rect(Rect {
                x: 0,
                y: 0,
                w: width,
                h: height,
            });
        } else {
            for index in 0..self.firmware_damage_count {
                self.copy_rect(self.firmware_damage[index]);
            }
        }
        self.firmware_damage_count = 0;
        self.firmware_full_damage = false;
    }

    fn virtio_rect(rect: Rect) -> crate::driver::virtio_gpu::VirtioGpuRect {
        crate::driver::virtio_gpu::VirtioGpuRect {
            x: rect.x as u32,
            y: rect.y as u32,
            width: rect.w as u32,
            height: rect.h as u32,
        }
    }

    fn copy_rect(&self, rect: Rect) {
        let width = self.object.width as usize;
        let stride = self.object.stride as usize;
        for row in rect.y..rect.bottom() {
            let source = &self.scanout[row * width + rect.x..row * width + rect.right()];
            let destination = unsafe { self.framebuffer.add(row * stride + rect.x) };
            if self.object.pixel_format == 1 {
                unsafe { copy_wide(source.as_ptr(), destination, rect.w) };
            } else {
                for (column, color) in source.iter().enumerate() {
                    unsafe {
                        core::ptr::write_volatile(destination.add(column), swap_red_blue(*color))
                    };
                }
            }
        }
    }
}

fn lerp_color(a: u32, b: u32, numerator: i64, denominator: i64) -> u32 {
    let channel = |shift: u32| {
        let from = ((a >> shift) & 0xff) as i64;
        let to = ((b >> shift) & 0xff) as i64;
        (from + (to - from) * numerator / denominator) as u32
    };
    (channel(16) << 16) | (channel(8) << 8) | channel(0)
}

fn swap_red_blue(color: u32) -> u32 {
    (color & 0x0000_ff00) | ((color & 0x00ff_0000) >> 16) | ((color & 0x0000_00ff) << 16)
}

/// Small encoder shared with the in-tree ring-3 shell image.  It mirrors the
/// public wire format and never bypasses kernel validation.
pub struct DisplayListBuilder {
    commands: Vec<Command>,
    payload: Vec<u8>,
    frame_id: u32,
}

impl DisplayListBuilder {
    pub fn new(frame_id: u32) -> Self {
        Self {
            commands: Vec::new(),
            payload: Vec::new(),
            frame_id,
        }
    }

    pub fn clear(&mut self, color: u32) {
        self.push(OP_CLEAR, 0, 0, 0, 0, 0, color, 0, 0, 0, 0);
    }

    pub fn fill(&mut self, x: i32, y: i32, w: u32, h: u32, color: u32) {
        self.push(OP_FILL_RECT, 0, x, y, w, h, color, 0, 0, 0, 0);
    }

    pub fn gradient(&mut self, x: i32, y: i32, w: u32, h: u32, top: u32, bottom: u32) {
        self.push(OP_VERTICAL_GRADIENT, 0, x, y, w, h, top, bottom, 0, 0, 0);
    }

    pub fn rounded(&mut self, x: i32, y: i32, w: u32, h: u32, radius: u16, color: u32) {
        self.push(OP_ROUNDED_RECT, 0, x, y, w, h, color, 0, radius, 0, 0);
    }

    pub fn stroke(&mut self, x: i32, y: i32, w: u32, h: u32, thickness: u8, color: u32) {
        self.push(OP_STROKE_RECT, 0, x, y, w, h, color, 0, 0, thickness, 0);
    }

    pub fn text(&mut self, x: i32, y: i32, scale: u8, color: u32, text: &[u8]) {
        let payload_offset = self.payload.len() as u32;
        self.payload.extend_from_slice(text);
        self.push(
            OP_TEXT,
            TEXT_TRANSPARENT,
            x,
            y,
            0,
            0,
            color,
            0,
            0,
            scale,
            payload_offset,
        );
    }

    #[allow(clippy::too_many_arguments)]
    fn push(
        &mut self,
        opcode: u16,
        flags: u16,
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        color0: u32,
        color1: u32,
        radius: u16,
        scale: u8,
        payload_offset: u32,
    ) {
        self.commands.push(Command {
            opcode,
            flags,
            x,
            y,
            w,
            h,
            color0,
            color1,
            payload_offset,
            payload_length: if opcode == OP_TEXT {
                self.payload.len() as u32 - payload_offset
            } else {
                0
            },
            radius,
            scale,
            font: 0,
        });
    }

    pub fn finish(self) -> Result<Vec<u8>, &'static str> {
        if self.commands.is_empty() || self.commands.len() > MAX_DISPLAY_COMMANDS {
            return Err("display list: invalid command count");
        }
        let command_bytes = self.commands.len() * DISPLAY_COMMAND_SIZE;
        let total = DISPLAY_HEADER_SIZE + command_bytes + self.payload.len();
        if total > MAX_DISPLAY_LIST_BYTES {
            return Err("display list: too large");
        }
        let mut bytes = vec![0u8; total];
        bytes[0..4].copy_from_slice(&DISPLAY_LIST_MAGIC.to_le_bytes());
        bytes[4..6].copy_from_slice(&DISPLAY_LIST_VERSION.to_le_bytes());
        bytes[6..8].copy_from_slice(&(self.commands.len() as u16).to_le_bytes());
        bytes[8..12].copy_from_slice(&(total as u32).to_le_bytes());
        bytes[12..16].copy_from_slice(&self.frame_id.to_le_bytes());
        for (index, command) in self.commands.iter().enumerate() {
            let base = DISPLAY_HEADER_SIZE + index * DISPLAY_COMMAND_SIZE;
            bytes[base..base + 2].copy_from_slice(&command.opcode.to_le_bytes());
            bytes[base + 2..base + 4].copy_from_slice(&command.flags.to_le_bytes());
            bytes[base + 4..base + 8].copy_from_slice(&command.x.to_le_bytes());
            bytes[base + 8..base + 12].copy_from_slice(&command.y.to_le_bytes());
            bytes[base + 12..base + 16].copy_from_slice(&command.w.to_le_bytes());
            bytes[base + 16..base + 20].copy_from_slice(&command.h.to_le_bytes());
            bytes[base + 20..base + 24].copy_from_slice(&command.color0.to_le_bytes());
            bytes[base + 24..base + 28].copy_from_slice(&command.color1.to_le_bytes());
            let payload_offset = if command.opcode == OP_TEXT {
                (DISPLAY_HEADER_SIZE + command_bytes) as u32 + command.payload_offset
            } else {
                0
            };
            bytes[base + 28..base + 32].copy_from_slice(&payload_offset.to_le_bytes());
            bytes[base + 32..base + 36].copy_from_slice(&command.payload_length.to_le_bytes());
            bytes[base + 36..base + 38].copy_from_slice(&command.radius.to_le_bytes());
            bytes[base + 38] = command.scale;
            bytes[base + 39] = command.font;
        }
        bytes[DISPLAY_HEADER_SIZE + command_bytes..].copy_from_slice(&self.payload);
        Ok(bytes)
    }
}

/// Boot splash hook: `paint` draws into the backbuffer and returns the
/// vertical band (top, bottom) it touched. The first paint (`full`) clears the
/// whole screen and presents it entirely.
pub fn splash_paint(full: bool, paint: impl FnOnce(&mut [u32], usize, usize) -> (usize, usize)) {
    let mut display = DISPLAY.lock();
    let Some(backend) = display.as_mut() else {
        return;
    };
    let (width, height) = backend.dimensions();
    if backend.backbuffer.len() < width * height {
        return;
    }
    if full {
        backend.backbuffer.fill(0x000b_0d10);
    }
    backend.sync_backbuffer();
    let (top, bottom) = paint(&mut backend.backbuffer[..width * height], width, height);
    if full {
        backend.full_damage = true;
        backend.firmware_full_damage = true;
    } else {
        let rect = Rect {
            x: 0,
            y: top,
            w: width,
            h: bottom.saturating_sub(top),
        };
        backend.damage(rect);
    }
    backend.present();
}

/// Copies `count` pixels with 16-byte stores, aligned where the destination is
/// video memory. Faster than `rep movs` under emulation, where each element of
/// a string instruction is a step of its own.
///
/// # Safety
/// Both pointers must be valid for `count` pixels and must not overlap.
unsafe fn copy_wide(mut source: *const u32, mut destination: *mut u32, mut count: usize) {
    use core::arch::x86_64::{_mm_loadu_si128, _mm_store_si128};
    while count > 0 && destination as usize & 15 != 0 {
        destination.write_volatile(source.read());
        (source, destination, count) = (source.add(1), destination.add(1), count - 1);
    }
    while count >= 16 {
        let from = source.cast::<core::arch::x86_64::__m128i>();
        let to = destination.cast::<core::arch::x86_64::__m128i>();
        let (a, b) = (_mm_loadu_si128(from), _mm_loadu_si128(from.add(1)));
        let (c, d) = (_mm_loadu_si128(from.add(2)), _mm_loadu_si128(from.add(3)));
        _mm_store_si128(to, a);
        _mm_store_si128(to.add(1), b);
        _mm_store_si128(to.add(2), c);
        _mm_store_si128(to.add(3), d);
        (source, destination, count) = (source.add(16), destination.add(16), count - 16);
    }
    while count > 0 {
        destination.write_volatile(source.read());
        (source, destination, count) = (source.add(1), destination.add(1), count - 1);
    }
}

/// The part of `new` that differs from `old`, as `start..end`.
fn changed_span(new: &[u32], old: &[u32]) -> Option<(usize, usize)> {
    // Eight pixels at a time: a comparison the compiler does with two vector
    // registers, much cheaper than the writes it saves.
    const BLOCK: usize = 8;
    let block = |line: &[u32], at: usize| <[u32; BLOCK]>::try_from(&line[at..at + BLOCK]).ok();
    let same = |at: usize| block(new, at) == block(old, at);
    let mut start = 0;
    while start + BLOCK <= new.len() && same(start) {
        start += BLOCK;
    }
    while start < new.len() && new[start] == old[start] {
        start += 1;
    }
    if start == new.len() {
        return None;
    }
    let mut end = new.len();
    while end >= start + BLOCK && same(end - BLOCK) {
        end -= BLOCK;
    }
    while new[end - 1] == old[end - 1] {
        end -= 1;
    }
    Some((start, end))
}

/// Presents the changed rectangles (x, y, width, height) of a frame produced
/// by the software Rayleigh backend. `everything` rewrites them in full, for
/// a frame that replaces whatever was on the screen.
///
/// `scanout` holds what the screen shows, so each line is compared with it and
/// only the pixels that differ are written, once, to video memory.
pub fn present_damage(
    pixels: &[u32],
    width: usize,
    height: usize,
    rects: &[(usize, usize, usize, usize)],
    everything: bool,
) {
    let mut guard = DISPLAY.lock();
    let Some(backend) = guard.as_mut() else {
        return;
    };
    if backend.dimensions() != (width, height) || pixels.len() < width * height {
        return;
    }
    // Lines that changed, as (row, start, end), and a box around those of each
    // rectangle for a device that takes rectangles.
    let mut spans: Vec<(usize, usize, usize)> = Vec::new();
    let mut boxes = [crate::driver::virtio_gpu::VirtioGpuRect::EMPTY; MAX_DAMAGE_RECTS];
    let mut box_count = 0;
    for &(x, y, w, h) in rects {
        if x + w > width || y + h > height {
            continue;
        }
        let mut bounds: Option<Rect> = None;
        for row in y..y + h {
            let line = row * width + x..row * width + x + w;
            let found = if everything {
                Some((0, w))
            } else {
                changed_span(&pixels[line.clone()], &backend.scanout[line])
            };
            let Some((start, end)) = found else {
                continue;
            };
            let (start, end) = (x + start, x + end);
            let span = row * width + start..row * width + end;
            // Both ranges are within the lengths checked above.
            unsafe {
                copy_wide(
                    pixels[span.clone()].as_ptr(),
                    backend.scanout[span.clone()].as_mut_ptr(),
                    span.len(),
                )
            };
            backend.backbuffer_behind = true;
            if spans.try_reserve(1).is_err() {
                backend.firmware_full_damage = true;
            } else {
                spans.push((row, start, end));
            }
            bounds = Some(match bounds {
                None => Rect {
                    x: start,
                    y: row,
                    w: end - start,
                    h: 1,
                },
                Some(b) => Rect {
                    x: b.x.min(start),
                    y: b.y,
                    w: b.right().max(end) - b.x.min(start),
                    h: row + 1 - b.y,
                },
            });
        }
        if let Some(bounds) = bounds {
            // Past the device's limit, the last box grows to take the rest.
            let next = SoftwareGpuBackend::virtio_rect(bounds);
            if box_count < MAX_DAMAGE_RECTS {
                boxes[box_count] = next;
                box_count += 1;
            } else {
                backend.firmware_full_damage = true;
            }
        }
    }
    if box_count == 0 {
        return;
    }
    let overflowed = backend.firmware_full_damage;
    if overflowed {
        boxes[0] = SoftwareGpuBackend::virtio_rect(Rect {
            x: 0,
            y: 0,
            w: width,
            h: height,
        });
        box_count = 1;
    }
    let presented = crate::driver::virtio_gpu::present_regions(
        &backend.scanout,
        width,
        height,
        width,
        &boxes[..box_count],
    );
    if matches!(presented, Ok(true)) {
        backend.firmware_full_damage = false;
    } else if overflowed {
        backend.flush_firmware_damage();
    } else {
        for (row, start, end) in spans {
            backend.copy_rect(Rect {
                x: start,
                y: row,
                w: end - start,
                h: 1,
            });
        }
    }
}

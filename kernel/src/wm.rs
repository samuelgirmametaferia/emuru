//! Window objects and the compositor protocol (syscall 13).
//!
//! Applications own windows and render their content into Rayleigh images
//! (on the GPU). The compositor — the desktop process — owns placement, focus
//! and decoration: it lists windows, samples their content images, routes
//! input to them and tells them about resizes. The kernel only brokers this:
//! it stores window state, enforces ownership, and wakes the right parties.

use crate::sleep::EventQueue;
use crate::sync::IrqSafeSpinlock;
use crate::usr::{self, ERR_INVALID, ERR_NOMEM, ERR_PERM};
use alloc::collections::{BTreeMap, VecDeque};
use alloc::vec::Vec;

pub const WIN_CREATE: u64 = 1;
pub const WIN_DESTROY: u64 = 2;
pub const WIN_SET_TITLE: u64 = 3;
pub const WIN_ATTACH: u64 = 4;
pub const WIN_PRESENT: u64 = 5;
pub const WIN_NEXT_EVENT: u64 = 6;
pub const WIN_INFO: u64 = 7;
pub const WM_CLAIM: u64 = 16;
pub const WM_LIST: u64 = 17;
pub const WM_POST: u64 = 18;
pub const WM_CONFIGURE: u64 = 19;
pub const WM_WAIT_INPUT: u64 = 20;

pub const FLAG_RESIZABLE: u32 = 1;
pub const FLAG_UNDECORATED: u32 = 2;
pub const FLAG_TRANSPARENT: u32 = 4;
pub const FLAG_CLOSED: u32 = 0x8000_0000;

pub const EVENT_KEY: u32 = 1;
pub const EVENT_MOTION: u32 = 2;
pub const EVENT_BUTTON: u32 = 3;
pub const EVENT_WHEEL: u32 = 4;
pub const EVENT_RESIZE: u32 = 5;
pub const EVENT_CLOSE: u32 = 6;
pub const EVENT_FOCUS: u32 = 7;

const TITLE_BYTES: usize = 64;
const MAX_WINDOWS: usize = 64;
const QUEUE_CAPACITY: usize = 256;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct WinEvent {
    pub kind: u32,
    pub window: u32,
    pub x: i32,
    pub y: i32,
    pub code: u32,
    pub value: i32,
    pub modifiers: u32,
    pub text: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CreateRequest {
    pub title: [u8; TITLE_BYTES],
    pub width: u32,
    pub height: u32,
    pub min_width: u32,
    pub min_height: u32,
    pub flags: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct TitleRequest {
    pub window: u32,
    pub reserved: u32,
    pub title: [u8; TITLE_BYTES],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AttachRequest {
    pub window: u32,
    pub image: u32,
    pub width: u32,
    pub height: u32,
}

/// Snapshot handed to the compositor and (for its own windows) to apps.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct WindowInfo {
    pub window: u32,
    pub flags: u32,
    pub owner: u64,
    pub image: u32,
    pub content_width: u32,
    pub content_height: u32,
    pub width: u32,
    pub height: u32,
    pub min_width: u32,
    pub min_height: u32,
    pub image_width: u32,
    pub image_height: u32,
    pub reserved: u32,
    pub serial: u64,
    pub title: [u8; TITLE_BYTES],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ConfigureRequest {
    pub window: u32,
    pub width: u32,
    pub height: u32,
    pub focused: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct PostRequest {
    pub window: u32,
    pub reserved: u32,
    pub event: WinEvent,
}

struct Window {
    owner: u64,
    flags: u32,
    title: [u8; TITLE_BYTES],
    width: u32,
    height: u32,
    min_width: u32,
    min_height: u32,
    image: u32,
    image_width: u32,
    image_height: u32,
    content_width: u32,
    content_height: u32,
    serial: u64,
    events: VecDeque<WinEvent>,
}

struct Wm {
    windows: BTreeMap<u32, Window>,
    next_id: u32,
    compositor: u64,
}

static WM: IrqSafeSpinlock<Wm> = IrqSafeSpinlock::new(Wm {
    windows: BTreeMap::new(),
    next_id: 1,
    compositor: 0,
});
/// Woken whenever any window changes or input arrives.
static COMPOSITOR_WAKE: EventQueue = EventQueue::new();
/// Woken whenever any application window receives an event.
static APP_WAKE: EventQueue = EventQueue::new();

pub fn notify_input() {
    COMPOSITOR_WAKE.wake_all();
}

fn info_of(id: u32, window: &Window) -> WindowInfo {
    WindowInfo {
        window: id,
        flags: window.flags,
        owner: window.owner,
        image: window.image,
        content_width: window.content_width,
        content_height: window.content_height,
        width: window.width,
        height: window.height,
        min_width: window.min_width,
        min_height: window.min_height,
        image_width: window.image_width,
        image_height: window.image_height,
        reserved: 0,
        serial: window.serial,
        title: window.title,
    }
}

fn sanitize_title(input: &[u8; TITLE_BYTES]) -> [u8; TITLE_BYTES] {
    let mut title = [0u8; TITLE_BYTES];
    for (index, byte) in input.iter().enumerate() {
        if *byte == 0 {
            break;
        }
        title[index] = if *byte < 0x20 { b' ' } else { *byte };
    }
    title[TITLE_BYTES - 1] = 0;
    title
}

/// Syscall 13 entry. `ctx_ptr` is needed for blocking operations.
pub unsafe fn syscall(ctx_ptr: *mut crate::objects::CpuContext) {
    let ctx = &mut *ctx_ptr;
    let (operation, argument, address, length) = (ctx.rdi, ctx.rsi, ctx.r10, ctx.r8);
    let Some(caller) = usr::caller() else {
        ctx.rax = ERR_PERM;
        return;
    };
    if !crate::process::current_has_graphics() {
        ctx.rax = ERR_PERM;
        return;
    }
    let pid = caller.pid;
    let result: Result<u64, u64> = match operation {
        WIN_CREATE => usr::read_struct::<CreateRequest>(address, length).and_then(|request| {
            let mut wm = WM.lock();
            if wm.windows.len() >= MAX_WINDOWS {
                return Err(ERR_NOMEM);
            }
            let width = request.width.clamp(64, 8192);
            let height = request.height.clamp(48, 8192);
            let id = wm.next_id;
            wm.next_id += 1;
            wm.windows.insert(
                id,
                Window {
                    owner: pid,
                    flags: request.flags & (FLAG_RESIZABLE | FLAG_UNDECORATED | FLAG_TRANSPARENT),
                    title: sanitize_title(&request.title),
                    width,
                    height,
                    min_width: request.min_width.clamp(64, width),
                    min_height: request.min_height.clamp(48, height),
                    image: 0,
                    image_width: 0,
                    image_height: 0,
                    content_width: 0,
                    content_height: 0,
                    serial: 0,
                    events: VecDeque::new(),
                },
            );
            drop(wm);
            COMPOSITOR_WAKE.wake_all();
            Ok(id as u64)
        }),
        WIN_DESTROY => {
            let removed = {
                let mut wm = WM.lock();
                match wm.windows.get(&(argument as u32)) {
                    Some(window) if window.owner == pid => wm.windows.remove(&(argument as u32)),
                    _ => None,
                }
            };
            COMPOSITOR_WAKE.wake_all();
            if removed.is_some() {
                Ok(0)
            } else {
                Err(ERR_INVALID)
            }
        }
        WIN_SET_TITLE => usr::read_struct::<TitleRequest>(address, length).and_then(|request| {
            let mut wm = WM.lock();
            let window = wm.windows.get_mut(&request.window).ok_or(ERR_INVALID)?;
            if window.owner != pid {
                return Err(ERR_PERM);
            }
            window.title = sanitize_title(&request.title);
            window.serial += 1;
            drop(wm);
            COMPOSITOR_WAKE.wake_all();
            Ok(0)
        }),
        WIN_ATTACH => usr::read_struct::<AttachRequest>(address, length).and_then(|request| {
            let compositor = WM.lock().compositor;
            if !crate::rayleigh::share_image(pid, request.image, compositor) {
                return Err(ERR_PERM);
            }
            let (image_width, image_height) =
                crate::rayleigh::image_size(request.image).ok_or(ERR_INVALID)?;
            let mut wm = WM.lock();
            let window = wm.windows.get_mut(&request.window).ok_or(ERR_INVALID)?;
            if window.owner != pid {
                return Err(ERR_PERM);
            }
            window.image = request.image;
            window.image_width = image_width;
            window.image_height = image_height;
            window.content_width = request.width.min(image_width);
            window.content_height = request.height.min(image_height);
            window.serial += 1;
            drop(wm);
            COMPOSITOR_WAKE.wake_all();
            Ok(0)
        }),
        WIN_PRESENT => {
            let mut wm = WM.lock();
            match wm.windows.get_mut(&(argument as u32)) {
                Some(window) if window.owner == pid => {
                    window.serial += 1;
                    drop(wm);
                    COMPOSITOR_WAKE.wake_all();
                    Ok(0)
                }
                _ => Err(ERR_INVALID),
            }
        }
        WIN_NEXT_EVENT => {
            // r10 = WinEvent output, rsi = timeout in microseconds.
            let event = {
                let mut wm = WM.lock();
                let mut found = None;
                for (_, window) in wm.windows.iter_mut() {
                    if window.owner == pid {
                        if let Some(event) = window.events.pop_front() {
                            found = Some(event);
                            break;
                        }
                    }
                }
                found
            };
            match event {
                Some(event) => usr::write_struct(address, &event).map(|_| 1),
                None if argument == 0 => Ok(0),
                None => {
                    crate::sleep::block(ctx_ptr, Some(&APP_WAKE), argument);
                    return;
                }
            }
        }
        WIN_INFO => {
            let wm = WM.lock();
            match wm.windows.get(&(argument as u32)) {
                Some(window) if window.owner == pid || wm.compositor == pid => {
                    let info = info_of(argument as u32, window);
                    drop(wm);
                    usr::write_struct(address, &info).map(|_| 0)
                }
                _ => Err(ERR_INVALID),
            }
        }
        WM_CLAIM => {
            let mut wm = WM.lock();
            if wm.compositor != 0 && wm.compositor != pid {
                Err(ERR_PERM)
            } else {
                wm.compositor = pid;
                Ok(0)
            }
        }
        WM_LIST => {
            let wm = WM.lock();
            if wm.compositor != pid {
                Err(ERR_PERM)
            } else {
                let capacity = length as usize / core::mem::size_of::<WindowInfo>();
                let infos: Vec<WindowInfo> = wm
                    .windows
                    .iter()
                    .take(capacity)
                    .map(|(id, window)| info_of(*id, window))
                    .collect();
                drop(wm);
                let bytes = core::slice::from_raw_parts(
                    infos.as_ptr() as *const u8,
                    infos.len() * core::mem::size_of::<WindowInfo>(),
                );
                usr::copy_out(address, bytes).map(|_| infos.len() as u64)
            }
        }
        WM_POST => usr::read_struct::<PostRequest>(address, length).and_then(|request| {
            let mut wm = WM.lock();
            if wm.compositor != pid {
                return Err(ERR_PERM);
            }
            let window = wm.windows.get_mut(&request.window).ok_or(ERR_INVALID)?;
            // Motion events coalesce so a fast mouse cannot flood a slow app.
            if request.event.kind == EVENT_MOTION {
                if let Some(last) = window.events.back_mut() {
                    if last.kind == EVENT_MOTION {
                        *last = request.event;
                        return Ok(0);
                    }
                }
            }
            if window.events.len() >= QUEUE_CAPACITY {
                window.events.pop_front();
            }
            let mut event = request.event;
            event.window = request.window;
            window.events.push_back(event);
            drop(wm);
            APP_WAKE.wake_all();
            Ok(0)
        }),
        WM_CONFIGURE => usr::read_struct::<ConfigureRequest>(address, length).and_then(|request| {
            let mut wm = WM.lock();
            if wm.compositor != pid {
                return Err(ERR_PERM);
            }
            let window = wm.windows.get_mut(&request.window).ok_or(ERR_INVALID)?;
            let width = request.width.clamp(window.min_width, 8192);
            let height = request.height.clamp(window.min_height, 8192);
            if width != window.width || height != window.height {
                window.width = width;
                window.height = height;
                window.events.push_back(WinEvent {
                    kind: EVENT_RESIZE,
                    window: request.window,
                    x: width as i32,
                    y: height as i32,
                    ..Default::default()
                });
                drop(wm);
                APP_WAKE.wake_all();
            }
            Ok(0)
        }),
        WM_WAIT_INPUT => {
            // r10 = InputEvent array, r8 = bytes, rsi = timeout (us). Returns
            // the number of events; blocks only when nothing is pending.
            if WM.lock().compositor != pid {
                Err(ERR_PERM)
            } else {
                let capacity =
                    (length as usize / core::mem::size_of::<crate::events::InputEvent>()).min(128);
                let mut events = [crate::events::InputEvent::default(); 128];
                crate::driver::virtio_input::poll();
                let count = crate::events::drain(&mut events[..capacity]);
                if count == 0 && argument != 0 {
                    crate::sleep::block(ctx_ptr, Some(&COMPOSITOR_WAKE), argument);
                    return;
                }
                let bytes = core::slice::from_raw_parts(
                    events.as_ptr() as *const u8,
                    count * core::mem::size_of::<crate::events::InputEvent>(),
                );
                usr::copy_out(address, bytes).map(|_| count as u64)
            }
        }
        _ => Err(ERR_INVALID),
    };
    ctx.rax = match result {
        Ok(value) => value,
        Err(error) => error,
    };
}

/// Process death removes its windows (and forgets a dead compositor).
pub fn release_pid(pid: u64) {
    {
        let mut wm = WM.lock();
        wm.windows.retain(|_, window| window.owner != pid);
        if wm.compositor == pid {
            wm.compositor = 0;
        }
    }
    COMPOSITOR_WAKE.wake_all();
}

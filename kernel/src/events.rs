//! Desktop input events: keys (Linux evdev key codes), absolute pointer,
//! buttons and wheel, with kernel-tracked modifier state. Producers are the
//! PS/2 IRQ and the virtio-input driver; the single consumer is the window
//! compositor, which routes events to windows.

use crate::sleep::EventQueue;
use crate::sync::IrqSafeSpinlock;
use core::sync::atomic::{AtomicI32, AtomicU32, Ordering};

pub const EVENT_KEY: u16 = 1;
pub const EVENT_POINTER: u16 = 2;
pub const EVENT_BUTTON: u16 = 3;
pub const EVENT_WHEEL: u16 = 4;

pub const MOD_SHIFT: u32 = 1;
pub const MOD_CTRL: u32 = 2;
pub const MOD_ALT: u32 = 4;
pub const MOD_META: u32 = 8;
pub const MOD_CAPS: u32 = 16;

pub const BUTTON_LEFT: u16 = 1;
pub const BUTTON_RIGHT: u16 = 2;
pub const BUTTON_MIDDLE: u16 = 3;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct InputEvent {
    pub kind: u16,
    pub code: u16,
    pub value: i32,
    pub x: i32,
    pub y: i32,
    pub modifiers: u32,
    pub reserved: u32,
    pub time_us: u64,
}

const CAPACITY: usize = 512;

struct Ring {
    events: [InputEvent; CAPACITY],
    head: usize,
    tail: usize,
}

static RING: IrqSafeSpinlock<Ring> = IrqSafeSpinlock::new(Ring {
    events: [InputEvent {
        kind: 0,
        code: 0,
        value: 0,
        x: 0,
        y: 0,
        modifiers: 0,
        reserved: 0,
        time_us: 0,
    }; CAPACITY],
    head: 0,
    tail: 0,
});
pub static WAKE: EventQueue = EventQueue::new();
static MODIFIERS: AtomicU32 = AtomicU32::new(0);
static POINTER_X: AtomicI32 = AtomicI32::new(0);
static POINTER_Y: AtomicI32 = AtomicI32::new(0);

pub fn modifiers() -> u32 {
    MODIFIERS.load(Ordering::Acquire)
}

pub fn pointer() -> (i32, i32) {
    (
        POINTER_X.load(Ordering::Acquire),
        POINTER_Y.load(Ordering::Acquire),
    )
}

fn push(mut event: InputEvent) {
    event.modifiers = modifiers();
    event.time_us = crate::sleep::now_us();
    if event.kind != EVENT_KEY {
        let (x, y) = pointer();
        event.x = x;
        event.y = y;
    }
    {
        let mut ring = RING.lock();
        if ring.tail.wrapping_sub(ring.head) >= CAPACITY {
            // Coalesce: drop the oldest event rather than the newest input.
            ring.head = ring.head.wrapping_add(1);
        }
        let slot = ring.tail % CAPACITY;
        ring.events[slot] = event;
        ring.tail = ring.tail.wrapping_add(1);
    }
    WAKE.wake_all();
    crate::wm::notify_input();
}

/// Drains up to `output.len()` events.
pub fn drain(output: &mut [InputEvent]) -> usize {
    let mut ring = RING.lock();
    let mut count = 0;
    while count < output.len() && ring.head != ring.tail {
        output[count] = ring.events[ring.head % CAPACITY];
        ring.head = ring.head.wrapping_add(1);
        count += 1;
    }
    count
}

pub fn pending() -> bool {
    let ring = RING.lock();
    ring.head != ring.tail
}

fn modifier_bit(code: u16) -> u32 {
    match code {
        42 | 54 => MOD_SHIFT,
        29 | 97 => MOD_CTRL,
        56 | 100 => MOD_ALT,
        125 | 126 => MOD_META,
        _ => 0,
    }
}

/// Reports a key by evdev code. `value`: 1 press, 0 release, 2 repeat.
pub fn key(code: u16, value: i32) {
    let bit = modifier_bit(code);
    if bit != 0 {
        if value == 0 {
            MODIFIERS.fetch_and(!bit, Ordering::AcqRel);
        } else {
            MODIFIERS.fetch_or(bit, Ordering::AcqRel);
        }
    }
    if code == 58 && value == 1 {
        MODIFIERS.fetch_xor(MOD_CAPS, Ordering::AcqRel);
    }
    push(InputEvent {
        kind: EVENT_KEY,
        code,
        value,
        ..Default::default()
    });
}

/// PS/2 set-1 scancode (already split into extended flag and make code).
pub fn key_from_set1(extended: bool, code: u8, pressed: bool) {
    let evdev: u16 = if !extended {
        // Set-1 make codes coincide with evdev codes for the base block.
        code as u16
    } else {
        match code {
            0x1c => 96,  // keypad enter
            0x1d => 97,  // right ctrl
            0x35 => 98,  // keypad slash
            0x38 => 100, // right alt
            0x47 => 102, // home
            0x48 => 103, // up
            0x49 => 104, // page up
            0x4b => 105, // left
            0x4d => 106, // right
            0x4f => 107, // end
            0x50 => 108, // down
            0x51 => 109, // page down
            0x52 => 110, // insert
            0x53 => 111, // delete
            0x5b => 125, // left meta
            0x5c => 126, // right meta
            0x5d => 127, // compose/menu
            _ => return,
        }
    };
    if evdev == 0 {
        return;
    }
    key(evdev, pressed as i32);
}

/// Absolute pointer position in screen pixels.
pub fn pointer_to(x: i32, y: i32) {
    let (old_x, old_y) = pointer();
    if old_x == x && old_y == y {
        return;
    }
    POINTER_X.store(x, Ordering::Release);
    POINTER_Y.store(y, Ordering::Release);
    push(InputEvent {
        kind: EVENT_POINTER,
        ..Default::default()
    });
}

pub fn pointer_by(dx: i32, dy: i32) {
    let (width, height) = crate::display::info()
        .map(|info| (info.width as i32, info.height as i32))
        .unwrap_or((1920, 1080));
    let (x, y) = pointer();
    pointer_to((x + dx).clamp(0, width - 1), (y + dy).clamp(0, height - 1));
}

pub fn button(button: u16, pressed: bool) {
    push(InputEvent {
        kind: EVENT_BUTTON,
        code: button,
        value: pressed as i32,
        ..Default::default()
    });
}

pub fn wheel(delta: i32) {
    push(InputEvent {
        kind: EVENT_WHEEL,
        value: delta,
        ..Default::default()
    });
}

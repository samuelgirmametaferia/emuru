//! Lock-free PS/2 keyboard event service.
//!
//! The IRQ path translates set-1 scancodes into a small byte stream and never
//! allocates or takes a lock. Ring-3 consumers receive those bytes only through
//! a typed input capability.

use crate::objects::{AuthorityRecord, EmuruHandle, PolicyId, TYPE_ID_KEYBOARD_INPUT};
use crate::sync::IrqSafeSpinlock;
use alloc::boxed::Box;
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU8, AtomicUsize, Ordering};

static WAITERS: IrqSafeSpinlock<crate::scheduler::waitqueue::WaitQueue> =
    IrqSafeSpinlock::new(crate::scheduler::waitqueue::WaitQueue::new());

pub const INPUT_READ_OPERATION: u8 = 1;
pub const INPUT_EVENT_OPERATION: u8 = 2;
pub const INPUT_READ_RIGHT: u64 = 1;
pub const MAX_INPUT_READ: usize = 256;
const QUEUE_CAPACITY: usize = 512;

static BYTES: [AtomicU8; QUEUE_CAPACITY] = [const { AtomicU8::new(0) }; QUEUE_CAPACITY];
static HEAD: AtomicUsize = AtomicUsize::new(0);
static TAIL: AtomicUsize = AtomicUsize::new(0);
static SHIFT: AtomicBool = AtomicBool::new(false);
static CONTROL: AtomicBool = AtomicBool::new(false);
// QEMU exposes the macOS Command keys as the PS/2 left/right GUI keys. Keep
// that state separate from Control so printable Command shortcuts can carry a
// lossless escape sequence while Command-letter retains familiar Mac editing.
static META: AtomicBool = AtomicBool::new(false);
static CAPS_LOCK: AtomicBool = AtomicBool::new(false);
static EXTENDED: AtomicBool = AtomicBool::new(false);
static INPUT_AUTHORITY: AtomicPtr<AuthorityRecord> = AtomicPtr::new(core::ptr::null_mut());

const I8042_STATUS: u16 = 0x64;
const I8042_COMMAND: u16 = 0x64;
const I8042_DATA: u16 = 0x60;

#[inline(always)]
unsafe fn port_read(port: u16) -> u8 {
    let value: u8;
    core::arch::asm!("in al, dx", in("dx") port, out("al") value,
                     options(nomem, nostack, preserves_flags));
    value
}

#[inline(always)]
unsafe fn port_write(port: u16, value: u8) {
    core::arch::asm!("out dx, al", in("dx") port, in("al") value,
                     options(nomem, nostack, preserves_flags));
}

unsafe fn wait_input_clear() -> bool {
    for _ in 0..100_000 {
        if port_read(I8042_STATUS) & 0x02 == 0 {
            return true;
        }
        core::hint::spin_loop();
    }
    false
}

unsafe fn wait_output_full() -> bool {
    for _ in 0..100_000 {
        if port_read(I8042_STATUS) & 0x01 != 0 {
            return true;
        }
        core::hint::spin_loop();
    }
    false
}

/// Put the legacy keyboard controller in a deterministic state instead of
/// inheriting firmware settings. Emuru consumes translated set-1 scancodes.
pub unsafe fn init_hardware() -> bool {
    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_COMMAND, 0xad); // disable first port while configuring

    // Discard firmware keystrokes and controller responses already queued.
    for _ in 0..32 {
        if port_read(I8042_STATUS) & 0x01 == 0 {
            break;
        }
        let _ = port_read(I8042_DATA);
    }

    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_COMMAND, 0x20); // read controller configuration byte
    if !wait_output_full() {
        return false;
    }
    let mut configuration = port_read(I8042_DATA);
    configuration |= 1 << 0; // enable IRQ1
    configuration |= 1 << 6; // translate keyboard set 2 to set 1
    configuration &= !(1 << 4); // enable first PS/2 port clock

    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_COMMAND, 0x60); // write controller configuration byte
    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_DATA, configuration);
    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_COMMAND, 0xae); // enable first port
    if !wait_input_clear() {
        return false;
    }
    port_write(I8042_DATA, 0xf4); // keyboard: enable scanning
    if !wait_output_full() {
        return false;
    }
    port_read(I8042_DATA) == 0xfa // keyboard ACK
}

pub fn authority() -> &'static AuthorityRecord {
    let existing = INPUT_AUTHORITY.load(Ordering::Acquire);
    if !existing.is_null() {
        return unsafe { &*existing };
    }
    let object = EmuruHandle::new(0, TYPE_ID_KEYBOARD_INPUT, 1);
    let policy = PolicyId::new(0x454d_5552_5549_4e50).unwrap();
    let leaked = Box::into_raw(Box::new(AuthorityRecord::new(object, policy, 1).unwrap()));
    match INPUT_AUTHORITY.compare_exchange(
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

/// Called directly from IRQ1. Unknown and release scancodes are ignored.
pub fn handle_scancode(scancode: u8) {
    if scancode == 0xe0 {
        EXTENDED.store(true, Ordering::Release);
        return;
    }
    let extended = EXTENDED.swap(false, Ordering::AcqRel);
    let released = scancode & 0x80 != 0;
    let code = scancode & 0x7f;
    crate::events::key_from_set1(extended, code, !released);
    match (extended, code) {
        (false, 0x2a | 0x36) => {
            SHIFT.store(!released, Ordering::Release);
            return;
        }
        (false, 0x1d) | (true, 0x1d) => {
            CONTROL.store(!released, Ordering::Release);
            return;
        }
        (true, 0x5b | 0x5c) => {
            META.store(!released, Ordering::Release);
            return;
        }
        (false, 0x3a) if !released => {
            CAPS_LOCK.fetch_xor(true, Ordering::AcqRel);
            return;
        }
        _ => {}
    }
    if released {
        return;
    }
    let shift = SHIFT.load(Ordering::Acquire);
    let caps = CAPS_LOCK.load(Ordering::Acquire);
    let control = CONTROL.load(Ordering::Acquire);
    let meta = META.load(Ordering::Acquire);
    if extended {
        if control || meta {
            let sequence: &[u8] = match code {
                0x4b => b"\x1b[101~", // previous terminal workspace
                0x4d => b"\x1b[102~", // next terminal workspace
                _ => b"",
            };
            if !sequence.is_empty() {
                for byte in sequence {
                    push(*byte);
                }
                return;
            }
        }
        let sequence: &[u8] = match code {
            0x48 => b"\x1b[A",
            0x50 => b"\x1b[B",
            0x4d => b"\x1b[C",
            0x4b => b"\x1b[D",
            0x47 => b"\x1b[H",
            0x4f => b"\x1b[F",
            0x49 => b"\x1b[5~",
            0x51 => b"\x1b[6~",
            0x53 => b"\x1b[3~",
            _ => b"",
        };
        for byte in sequence {
            push(*byte);
        }
        return;
    }

    let mut byte = match code {
        0x01 => 0x1b,
        0x02..=0x0b => {
            let index = (code - 0x02) as usize;
            if shift {
                b"!@#$%^&*()"[index]
            } else {
                b"1234567890"[index]
            }
        }
        0x0c => {
            if shift {
                b'_'
            } else {
                b'-'
            }
        }
        0x0d => {
            if shift {
                b'+'
            } else {
                b'='
            }
        }
        0x0e => 0x7f,
        0x0f => b'\t',
        0x10..=0x19 => b"qwertyuiop"[(code - 0x10) as usize],
        0x1a => {
            if shift {
                b'{'
            } else {
                b'['
            }
        }
        0x1b => {
            if shift {
                b'}'
            } else {
                b']'
            }
        }
        0x1c => b'\n',
        0x1e..=0x26 => b"asdfghjkl"[(code - 0x1e) as usize],
        0x27 => {
            if shift {
                b':'
            } else {
                b';'
            }
        }
        0x28 => {
            if shift {
                b'\"'
            } else {
                b'\''
            }
        }
        0x29 => {
            if shift {
                b'~'
            } else {
                b'`'
            }
        }
        0x2b => {
            if shift {
                b'|'
            } else {
                b'\\'
            }
        }
        0x2c..=0x32 => b"zxcvbnm"[(code - 0x2c) as usize],
        0x33 => {
            if shift {
                b'<'
            } else {
                b','
            }
        }
        0x34 => {
            if shift {
                b'>'
            } else {
                b'.'
            }
        }
        0x35 => {
            if shift {
                b'?'
            } else {
                b'/'
            }
        }
        0x39 => b' ',
        _ => return,
    };
    // Private terminal sequences for Command-plus/minus. Unlike treating
    // Command as Control globally, this preserves ordinary punctuation and
    // lets ring-3 applications implement deterministic zoom shortcuts.
    if meta && (byte == b'+' || byte == b'=') {
        for byte in b"\x1b[43~" {
            push(*byte);
        }
        return;
    }
    if meta && byte == b'-' {
        for byte in b"\x1b[45~" {
            push(*byte);
        }
        return;
    }
    if byte.is_ascii_alphabetic() {
        if shift ^ caps {
            byte = byte.to_ascii_uppercase();
        }
        if control || meta {
            byte = byte.to_ascii_lowercase() - b'a' + 1;
        }
    }
    push(byte);
}

fn push(byte: u8) {
    let tail = TAIL.load(Ordering::Relaxed);
    let head = HEAD.load(Ordering::Acquire);
    if tail.wrapping_sub(head) >= QUEUE_CAPACITY {
        return;
    }
    BYTES[tail % QUEUE_CAPACITY].store(byte, Ordering::Relaxed);
    TAIL.store(tail.wrapping_add(1), Ordering::Release);
    wake_waiters();
}

fn wake_waiters() {
    let mut waiters = WAITERS.lock();
    while let Some(task) = unsafe { waiters.dequeue() } {
        unsafe {
            crate::scheduler::wake_input_task(task);
        }
    }
}

/// Parks the current scheduler task on the capability-addressed input event.
/// The saved syscall returns zero after wakeup, causing userspace to retry and
/// copy the now-available bytes without holding process or capability locks.
pub unsafe fn park_current(ctx_ptr: *mut crate::objects::CpuContext) -> bool {
    let cpu = crate::scheduler::percpu::cpu_id();
    let Some(task) = crate::scheduler::percpu::current_task(cpu) else {
        return false;
    };
    let mut waiters = WAITERS.lock();
    // Close read-empty versus waiter-enqueue. Producers publish the byte before
    // taking this same lock to wake tasks.
    if HEAD.load(Ordering::Acquire) != TAIL.load(Ordering::Acquire) {
        return false;
    }
    (*ctx_ptr).rax = 0;
    waiters.enqueue(task);
    drop(waiters);
    crate::scheduler::reschedule_from_interrupt(cpu, ctx_ptr);
    true
}

pub fn read(destination: &mut [u8]) -> usize {
    let mut count = 0;
    while count < destination.len() {
        let head = HEAD.load(Ordering::Relaxed);
        let tail = TAIL.load(Ordering::Acquire);
        if head == tail {
            break;
        }
        destination[count] = BYTES[head % QUEUE_CAPACITY].load(Ordering::Relaxed);
        HEAD.store(head.wrapping_add(1), Ordering::Release);
        count += 1;
    }
    count
}

/// Waits without burning a core. The syscall path invokes this with interrupts
/// masked; each HLT window enables them just long enough for IRQ delivery.
pub unsafe fn blocking_read(destination: &mut [u8]) -> usize {
    loop {
        let count = read(destination);
        if count != 0 {
            return count;
        }
        core::arch::asm!("sti", "hlt", "cli", options(nomem, nostack));
    }
}

/// Waits for one interrupt window and then returns all input currently queued.
/// This lets event-loop clients animate without spinning or inventing a timer
/// capability while preserving the ordinary indefinitely-blocking read ABI.
pub unsafe fn read_after_event(destination: &mut [u8]) -> usize {
    let count = read(destination);
    if count != 0 {
        return count;
    }
    core::arch::asm!("sti", "hlt", "cli", options(nomem, nostack));
    read(destination)
}

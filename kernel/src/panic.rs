// src/panic.rs

use crate::BootInfoT;
extern crate alloc;

const MAX_SCREEN_PIXELS: usize = 1920 * 1080;
const MAX_U64_BLOCKS: usize = MAX_SCREEN_PIXELS / 2;

static mut CURRENT_FRAME_BUFFER: [u64; MAX_U64_BLOCKS] = [0; MAX_U64_BLOCKS];
static mut NEXT_FRAME_BUFFER: [u64; MAX_U64_BLOCKS] = [0; MAX_U64_BLOCKS];
static mut GLOBAL_BOOT_INFO: *const BootInfoT = core::ptr::null();

pub unsafe fn init(boot_info: *const BootInfoT) {
    GLOBAL_BOOT_INFO = boot_info;
}

static mut IS_E0: bool = false;

/// Polls the PS/2 keyboard controller (Port 0x60/0x64) for scancodes
unsafe fn read_char_ps2() -> Option<u8> {
    let status: u8;
    core::arch::asm!("in al, 0x64", out("al") status, options(nomem, nostack, preserves_flags));

    if (status & 1) != 0 {
        let scancode: u8;
        core::arch::asm!("in al, 0x60", out("al") scancode, options(nomem, nostack, preserves_flags));

        if scancode == 0xE0 {
            IS_E0 = true;
            return None;
        }

        let is_up = (scancode & 0x80) != 0;
        let base_scancode = scancode & 0x7F;

        if !is_up {
            let was_e0 = IS_E0;
            IS_E0 = false;

            if was_e0 {
                match base_scancode {
                    0x48 => return Some(0xE1), // Arrow Up special code
                    0x50 => return Some(0xE2), // Arrow Down special code
                    _ => {}
                }
            }

            match base_scancode {
                0x1C => Some(b'\n'), // Enter
                0x0E => Some(0x08),  // Backspace
                0x02 => Some(b'1'),
                0x03 => Some(b'2'),
                0x04 => Some(b'3'),
                0x05 => Some(b'4'),
                0x06 => Some(b'5'),
                0x07 => Some(b'6'),
                0x08 => Some(b'7'),
                0x09 => Some(b'8'),
                0x0A => Some(b'9'),
                0x0B => Some(b'0'),
                0x10 => Some(b'q'),
                0x11 => Some(b'w'),
                0x12 => Some(b'e'),
                0x13 => Some(b'r'),
                0x14 => Some(b't'),
                0x15 => Some(b'y'),
                0x16 => Some(b'u'),
                0x17 => Some(b'i'),
                0x18 => Some(b'o'),
                0x19 => Some(b'p'),
                0x1E => Some(b'a'),
                0x1F => Some(b's'),
                0x20 => Some(b'd'),
                0x21 => Some(b'f'),
                0x22 => Some(b'g'),
                0x23 => Some(b'h'),
                0x24 => Some(b'j'),
                0x25 => Some(b'k'),
                0x26 => Some(b'l'),
                0x2C => Some(b'z'),
                0x2D => Some(b'x'),
                0x2E => Some(b'c'),
                0x2F => Some(b'v'),
                0x30 => Some(b'b'),
                0x31 => Some(b'n'),
                0x32 => Some(b'm'),
                0x39 => Some(b' '),
                0x33 => Some(b','),
                0x34 => Some(b'.'),
                0x35 => Some(b'/'),
                _ => None,
            }
        } else {
            IS_E0 = false;
            None
        }
    } else {
        None
    }
}

/// Helper to parse hexadecimal strings like "0x1000" or "1000"
fn parse_hex(s: &str) -> Option<u64> {
    let clean = s.strip_prefix("0x").unwrap_or(s);
    u64::from_str_radix(clean, 16).ok()
}

struct StackWriter {
    buf: [u8; 256],
    len: usize,
}

impl StackWriter {
    fn new() -> Self {
        Self {
            buf: [0; 256],
            len: 0,
        }
    }

    fn as_str(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }
}

impl core::fmt::Write for StackWriter {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let bytes = s.as_bytes();
        let limit = self.buf.len() - self.len;
        let to_copy = core::cmp::min(bytes.len(), limit);
        self.buf[self.len..self.len + to_copy].copy_from_slice(&bytes[..to_copy]);
        self.len += to_copy;
        Ok(())
    }
}

pub unsafe fn run_fallback_console(title: &str, message: &str, extra: Option<&str>) -> ! {
    use core::fmt::Write;
    core::arch::asm!("cli", options(nomem, nostack, preserves_flags));
    crate::serial_log!(
        "EMURU PANIC: {} | {} | {}",
        title,
        message,
        extra.unwrap_or("")
    );

    if !GLOBAL_BOOT_INFO.is_null() {
        let fb = &(*GLOBAL_BOOT_INFO).framebuffer;
        let width = fb.width as usize;
        let height = fb.height as usize;
        let needed_u64_blocks = (width * height) / 2;

        if fb.base_addr != 0 && needed_u64_blocks <= MAX_U64_BLOCKS {
            let current_slice = &mut CURRENT_FRAME_BUFFER[..needed_u64_blocks];
            let next_slice = &mut NEXT_FRAME_BUFFER[..needed_u64_blocks];

            let raw_engine = fb_console::engine::RawEngine::new(
                fb.base_addr as *mut u32,
                width,
                height,
                fb.pixels_per_scanline as usize,
                current_slice,
                next_slice,
            );

            let mut panic_console = fb_console::FallbackConsole::new(raw_engine);
            crate::interrupts::register_console(&mut panic_console);

            panic_console.log_kernel_output(title, fb_console::engine::ConsoleColor(0xF38BA8));
            panic_console.log_kernel_output(message, fb_console::engine::ConsoleColor::WHITE);

            if let Some(ext) = extra {
                panic_console.log_kernel_output(ext, fb_console::engine::ConsoleColor(0xF9E2AF));
            }

            panic_console.log_kernel_output(
                "Fallback debug shell active. Type 'help'.\n\n",
                fb_console::engine::ConsoleColor::MATRIX_GREEN,
            );

            // Render the initial view once before entering the loop
            panic_console.update_display();

            loop {
                if let Some(c) = read_char_ps2() {
                    if c == b'\n' {
                        panic_console
                            .log_kernel_output("\n", fb_console::engine::ConsoleColor::WHITE);

                        let mut cmd_buf = [0u8; 64];
                        let cmd_len = if let Some(cmd) = panic_console.get_command() {
                            let trimmed = cmd.trim();
                            let len = core::cmp::min(trimmed.len(), 64);
                            cmd_buf[..len].copy_from_slice(&trimmed.as_bytes()[..len]);
                            len
                        } else {
                            0
                        };

                        if cmd_len > 0 {
                            let trimmed = core::str::from_utf8(&cmd_buf[..cmd_len]).unwrap_or("");

                            // Echo the entered command into the history so it scrolls up
                            {
                                let mut writer = StackWriter::new();
                                let _ = core::write!(writer, "(Debug) Fallback >> {}", trimmed);
                                panic_console.log_kernel_output(
                                    writer.as_str(),
                                    fb_console::engine::ConsoleColor(0x89B4FA),
                                );
                            }

                            let mut parts = trimmed.split_whitespace();
                            let base_cmd = parts.next().unwrap_or("");

                            match base_cmd {
                                "help" => {
                                    panic_console.log_kernel_output(
                                        "Available Diagnostic Commands:\n",
                                        fb_console::engine::ConsoleColor(0x89B4FA),
                                    );
                                    panic_console.log_kernel_output(
                                        "  help                 - Display this help menu\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  clear                - Clear text output interface\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  regs                 - Dump CPU control registers (CR2, CR3)\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  cores                - Dump number of active secondary CPU cores\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  tasks                - List all allocated tasks and execution registers\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  heap                 - Inspect global allocator status\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  pmm                  - Inspect physical memory manager stats\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  vmm <hex_addr>       - Walk page table hierarchy for address\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  memdump <addr> <len> - Dump raw memory bytes in hex/ASCII\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  apic                 - Dump Local APIC registers\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                    panic_console.log_kernel_output(
                                        "  reboot               - Trigger hardware system reboot\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                }
                                "clear" => {
                                    panic_console.clear_command();
                                    panic_console.log_kernel_output(
                                        "Console output refreshed.\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                }
                                "regs" => {
                                    let mut cr2: u64;
                                    let mut cr3: u64;
                                    core::arch::asm!("mov {}, cr2", out(reg) cr2, options(nostack, preserves_flags));
                                    core::arch::asm!("mov {}, cr3", out(reg) cr3, options(nostack, preserves_flags));

                                    let mut writer = StackWriter::new();
                                    let _ = core::write!(
                                        writer,
                                        "Control Registers:\n  CR2 (Fault Address): 0x{:016X}\n  CR3 (PML4 Base):     0x{:016X}\n",
                                        cr2,
                                        cr3
                                    );
                                    panic_console.log_kernel_output(
                                        writer.as_str(),
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                }
                                "cores" => {
                                    use crate::scheduler::smp::ACTIVE_CORES;
                                    let active =
                                        ACTIVE_CORES.load(core::sync::atomic::Ordering::SeqCst);
                                    let mut writer = StackWriter::new();
                                    let _ = core::write!(writer, "Active SMP Cores: {}\n", active);
                                    panic_console.log_kernel_output(
                                        writer.as_str(),
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                }
                                "tasks" => {
                                    let slab_guard = crate::scheduler::THREAD_SLAB.lock();
                                    if let Some(thread_slab) = slab_guard.as_ref() {
                                        panic_console.log_kernel_output(
                                            "Thread Slab Task Inventory:\n",
                                            fb_console::engine::ConsoleColor(0x89B4FA),
                                        );
                                        for idx in 0..128 {
                                            let gen = thread_slab
                                                .get_generation_by_index(idx)
                                                .unwrap_or(0);
                                            let handle =
                                                crate::objects::TypedHandle::from_raw_handle(
                                                    crate::objects::EmuruHandle::new(
                                                        idx as u32,
                                                        crate::objects::TYPE_ID_TASK,
                                                        gen,
                                                    ),
                                                );
                                            if let Some(task) = thread_slab.get(handle) {
                                                let mut writer = StackWriter::new();
                                                let state_str = match task.state {
                                                    crate::objects::TaskState::Running => "RUNNING",
                                                    crate::objects::TaskState::Ready => "READY  ",
                                                    crate::objects::TaskState::Blocked => "BLOCKED",
                                                    crate::objects::TaskState::Uninitialized => {
                                                        "UNINIT "
                                                    }
                                                    crate::objects::TaskState::Terminated => {
                                                        "TERMINATED"
                                                    }
                                                };
                                                let _ = core::write!(
                                                    writer,
                                                    "  [{}] Priority: {}, State: {}, RIP: 0x{:X}, RSP: 0x{:X}\n",
                                                    idx,
                                                    task.priority,
                                                    state_str,
                                                    task.context.rip,
                                                    task.context.rsp
                                                );
                                                panic_console.log_kernel_output(
                                                    writer.as_str(),
                                                    fb_console::engine::ConsoleColor::WHITE,
                                                );
                                            }
                                        }
                                    } else {
                                        panic_console.log_kernel_output(
                                            "Thread Slab uninitialized.\n",
                                            fb_console::engine::ConsoleColor(0xF38BA8),
                                        );
                                    }
                                }
                                "heap" => {
                                    panic_console.log_kernel_output(
                                        "Heap Status: 3-Tier Slab/Global Allocator active.\n",
                                        fb_console::engine::ConsoleColor::WHITE,
                                    );
                                }
                                "pmm" => {
                                    panic_console.log_kernel_output("PMM Status: Tier-1 Physical Frame Allocator initialized.\n", fb_console::engine::ConsoleColor::WHITE);
                                }
                                "vmm" => {
                                    if let Some(arg) = parts.next() {
                                        if let Some(virt_addr) = parse_hex(arg) {
                                            let mut cr3: u64;
                                            core::arch::asm!("mov {}, cr3", out(reg) cr3, options(nostack, preserves_flags));
                                            let pml4_phys = cr3 & 0x000FFFFffffff000;

                                            let mut writer = StackWriter::new();
                                            let _ = core::write!(
                                                writer,
                                                "VMM Walk for 0x{:X}:\n  Active CR3 PML4 Phys: 0x{:X}\n  (Virtual translation active via HHDM)\n",
                                                virt_addr,
                                                pml4_phys
                                            );
                                            panic_console.log_kernel_output(
                                                writer.as_str(),
                                                fb_console::engine::ConsoleColor::WHITE,
                                            );
                                        } else {
                                            panic_console.log_kernel_output("Invalid address format. Use hex (e.g., vmm 0x1000)\n", fb_console::engine::ConsoleColor(0xF38BA8));
                                        }
                                    } else {
                                        panic_console.log_kernel_output(
                                            "Usage: vmm <hex_virtual_address>\n",
                                            fb_console::engine::ConsoleColor(0xF38BA8),
                                        );
                                    }
                                }
                                "memdump" => {
                                    let arg1 = parts.next();
                                    let arg2 = parts.next();
                                    if let (Some(a1), Some(a2)) = (arg1, arg2) {
                                        if let (Some(addr), Some(len)) =
                                            (parse_hex(a1), parse_hex(a2))
                                        {
                                            let ptr = addr as *const u8;

                                            {
                                                let mut writer = StackWriter::new();
                                                let _ = core::write!(
                                                    writer,
                                                    "Memory Dump @ 0x{:X} (Length: {} bytes):\n",
                                                    addr,
                                                    len
                                                );
                                                panic_console.log_kernel_output(
                                                    writer.as_str(),
                                                    fb_console::engine::ConsoleColor(0x89B4FA),
                                                );
                                            }

                                            let mut i = 0;
                                            while i < len {
                                                let mut writer = StackWriter::new();
                                                let _ = core::write!(writer, "{:016X}: ", addr + i);
                                                let chunk_len = core::cmp::min(16, len - i);
                                                for j in 0..16 {
                                                    if j < chunk_len {
                                                        let byte = core::ptr::read_volatile(
                                                            ptr.add((i + j) as usize),
                                                        );
                                                        let _ =
                                                            core::write!(writer, "{:02X} ", byte);
                                                    } else {
                                                        let _ = core::write!(writer, "   ");
                                                    }
                                                }
                                                let _ = core::write!(writer, "\n");
                                                panic_console.log_kernel_output(
                                                    writer.as_str(),
                                                    fb_console::engine::ConsoleColor::WHITE,
                                                );
                                                i += 16;
                                            }
                                        } else {
                                            panic_console.log_kernel_output("Invalid parameters. Usage: memdump <hex_addr> <len>\n", fb_console::engine::ConsoleColor(0xF38BA8));
                                        }
                                    } else {
                                        panic_console.log_kernel_output(
                                            "Usage: memdump <hex_addr> <len>\n",
                                            fb_console::engine::ConsoleColor(0xF38BA8),
                                        );
                                    }
                                }
                                "reboot" => {
                                    panic_console.log_kernel_output(
                                        "Initiating system reset via 8042 controller...\n",
                                        fb_console::engine::ConsoleColor(0xF38BA8),
                                    );
                                    core::arch::asm!("out 0x64, al", in("al") 0xFEu8, options(nostack, preserves_flags));
                                    loop {}
                                }
                                "apic" => {
                                    let lapic_base = crate::interrupts::apic::get_lapic_base();
                                    if lapic_base == 0 {
                                        panic_console.log_kernel_output(
                                            "APIC not initialized\n",
                                            fb_console::engine::ConsoleColor(0xF38BA8),
                                        );
                                    } else {
                                        unsafe fn read_apic_reg(base: u64, offset: u32) -> u32 {
                                            core::ptr::read_volatile(
                                                (base + offset as u64) as *const u32,
                                            )
                                        }

                                        let lapic_id = unsafe { read_apic_reg(lapic_base, 0x020) };
                                        let lapic_ver = unsafe { read_apic_reg(lapic_base, 0x030) };
                                        let icr_low = unsafe { read_apic_reg(lapic_base, 0x300) };
                                        let icr_high = unsafe { read_apic_reg(lapic_base, 0x310) };
                                        let esr = unsafe { read_apic_reg(lapic_base, 0x280) };

                                        let mut writer = StackWriter::new();
                                        let _ = core::write!(
                                            writer,
                                            "Local APIC Registers:\n  Base: 0x{:X}\n  LAPIC ID: 0x{:X}\n  Version: 0x{:X}\n  ICR Low: 0x{:X}\n  ICR High: 0x{:X}\n  Error Status: 0x{:X}\n",
                                            lapic_base, lapic_id, lapic_ver, icr_low, icr_high, esr
                                        );
                                        panic_console.log_kernel_output(
                                            writer.as_str(),
                                            fb_console::engine::ConsoleColor::WHITE,
                                        );
                                    }
                                }
                                "" => {}
                                other => {
                                    let mut writer = StackWriter::new();
                                    let _ = core::write!(
                                        writer,
                                        "Unknown command: '{}'. Type 'help' for options.\n",
                                        other
                                    );
                                    panic_console.log_kernel_output(
                                        writer.as_str(),
                                        fb_console::engine::ConsoleColor(0xF38BA8),
                                    );
                                }
                            }
                        }

                        panic_console.clear_command();
                    } else if c == 0x08 {
                        panic_console.pop_char();
                    } else if c == 0xE1 {
                        // Arrow Up: scroll up
                        panic_console.scroll_offset = panic_console.scroll_offset.saturating_add(1);
                    } else if c == 0xE2 {
                        // Arrow Down: scroll down
                        panic_console.scroll_offset = panic_console.scroll_offset.saturating_sub(1);
                    } else {
                        panic_console.push_char(c);
                    }

                    // Render changes only when something was actually processed
                    panic_console.update_display();
                }

                core::hint::spin_loop();
            }
        }
    }

    loop {
        core::hint::spin_loop();
    }
}

// Minimal serial-port fallback writer (COM1: 0x3F8). Uses only inline asm and stack buffers.
pub unsafe fn serial_write_bytes(data: &[u8]) {
    #[cfg(target_arch = "x86_64")]
    {
        for &b in data {
            core::arch::asm!(
                "out dx, al",
                in("dx") 0x3F8_u16,
                in("al") b,
                options(nomem, nostack, preserves_flags)
            );
        }
    }
    #[cfg(not(target_arch = "x86_64"))]
    {
        // Non-x86 hosts: no-op
        let _ = data;
    }
}
unsafe fn serial_fallback(msg: &str) -> ! {
    // Header to make it obvious in captured serial logs
    let _hdr = b"\nEMURU PANIC (serial fallback)\n";
    serial_write_bytes(_hdr);
    serial_write_bytes(msg.as_bytes());
    // Provide an obvious marker that we've halted for debugging
    serial_write_bytes(b"-- HALTING --\n");
    loop {
        core::arch::asm!("hlt", options(nomem, nostack, preserves_flags));
    }
}

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    use core::fmt::Write;
    crate::serial::finish();
    unsafe {
        static mut PANIC_IN_PROGRESS: bool = false;
        if PANIC_IN_PROGRESS {
            let mut w = StackWriter::new();
            let _ = core::write!(w, "Recursive panic detected.\n");
            serial_fallback(w.as_str());
        }
        PANIC_IN_PROGRESS = true;

        let mut msg_writer = StackWriter::new();
        let _ = core::write!(msg_writer, "Error: {}\n", info.message());

        let mut loc_writer = StackWriter::new();
        let has_loc = if let Some(location) = info.location() {
            let _ = core::write!(
                loc_writer,
                "Location: {}:{}:{}\n",
                location.file(),
                location.line(),
                location.column()
            );
            true
        } else {
            false
        };

        // Attempt to enter rich framebuffer fallback console; if framebuffer is unavailable or unsafe, fall back to serial.
        if !GLOBAL_BOOT_INFO.is_null() {
            let fb = &(*GLOBAL_BOOT_INFO).framebuffer;
            let width = fb.width as usize;
            let height = fb.height as usize;
            let needed_u64_blocks = (width * height) / 2;

            if fb.base_addr != 0 && needed_u64_blocks <= MAX_U64_BLOCKS {
                run_fallback_console(
                    "\n!!! CRITICAL KERNEL PANIC !!!\n",
                    msg_writer.as_str(),
                    if has_loc {
                        Some(loc_writer.as_str())
                    } else {
                        None
                    },
                );
            } else {
                // Simple serial fallback if framebuffer is invalid
                serial_fallback(msg_writer.as_str());
            }
        } else {
            serial_fallback(msg_writer.as_str());
        }
    }
}

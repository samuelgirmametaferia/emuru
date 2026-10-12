// fb_console/src/lib.rs
#![no_std]
pub mod engine;
pub mod font;

use engine::{ConsoleColor, RawEngine, TextLayout};

// Configuration Metrics
const MAX_HISTORY_LINES: usize = 128;
const MAX_LINE_LENGTH: usize = 128;
const MAX_COMMAND_LENGTH: usize = 64;

/// Struct tracking an individual line in the kernel history logs
#[derive(Copy, Clone)]
struct LogLine {
    bytes: [u8; MAX_LINE_LENGTH],
    len: usize,
    color: ConsoleColor,
}
#[inline(always)]
unsafe fn inb(port: u16) -> u8 {
    #[cfg(target_arch = "x86_64")]
    {
        let value: u8;
        core::arch::asm!(
            "in al, dx",
            in("dx") port,
            out("al") value,
            options(nomem, nostack, preserves_flags)
        );
        value
    }
    #[cfg(not(target_arch = "x86_64"))]
    {
        // Non-x86 hosts: return 0 for builds/emulation that don't support port I/O
        0
    }
}

impl Default for LogLine {
    fn default() -> Self {
        Self {
            bytes: [0; MAX_LINE_LENGTH],
            len: 0,
            color: ConsoleColor::WHITE,
        }
    }
}

/// The definitive state machine for our fallback debugger console
pub struct FallbackConsole {
    engine: RawEngine,

    // History Tracking Layout
    history: [LogLine; MAX_HISTORY_LINES],
    history_head: usize,  // Points to the next write slot
    history_count: usize, // Total valid lines currently logged

    // Interactive Command Line Buffer
    cmd_buffer: [u8; MAX_COMMAND_LENGTH],
    cmd_len: usize,

    pub shift_pressed: bool,
    pub is_e0: bool,

    // Scroll state offset for viewport translation
    pub scroll_offset: usize,
}

impl FallbackConsole {
    pub fn process_scancode(&mut self, scancode: u8) {
        // 1. Handle extended prefix (0xE0)
        if scancode == 0xE0 {
            self.is_e0 = true;
            return;
        }

        // Clear E0 flag for subsequent byte
        let _is_extended = self.is_e0;
        self.is_e0 = false;

        // 2. Track Shift key state (Make & Break codes)
        match scancode {
            0x2A | 0x36 => {
                self.shift_pressed = true;
                return;
            } // Left/Right Shift pressed
            0xAA | 0xB6 => {
                self.shift_pressed = false;
                return;
            } // Left/Right Shift released
            _ => {}
        }

        // 3. Ignore all other key release events (scancode >= 0x80)
        if (scancode & 0x80) != 0 {
            return;
        }

        // 4. Map make scancodes to ASCII (with Shift support)
        let ascii_byte = match scancode {
            0x01 => 27, // ESC
            0x02..=0x0B => {
                let nums = b"1234567890";
                let syms = b"!@#$%^&*()";
                let idx = (scancode - 0x02) as usize;
                if self.shift_pressed {
                    syms[idx]
                } else {
                    nums[idx]
                }
            }
            0x0C => {
                if self.shift_pressed {
                    b'_'
                } else {
                    b'-'
                }
            }
            0x0D => {
                if self.shift_pressed {
                    b'+'
                } else {
                    b'='
                }
            }
            0x0E => 8,     // Backspace
            0x0F => b'\t', // Tab
            0x10 => {
                if self.shift_pressed {
                    b'Q'
                } else {
                    b'q'
                }
            }
            0x11 => {
                if self.shift_pressed {
                    b'W'
                } else {
                    b'w'
                }
            }
            0x12 => {
                if self.shift_pressed {
                    b'E'
                } else {
                    b'e'
                }
            }
            0x13 => {
                if self.shift_pressed {
                    b'R'
                } else {
                    b'r'
                }
            }
            0x14 => {
                if self.shift_pressed {
                    b'T'
                } else {
                    b't'
                }
            }
            0x15 => {
                if self.shift_pressed {
                    b'Y'
                } else {
                    b'y'
                }
            }
            0x16 => {
                if self.shift_pressed {
                    b'U'
                } else {
                    b'u'
                }
            }
            0x17 => {
                if self.shift_pressed {
                    b'I'
                } else {
                    b'i'
                }
            }
            0x18 => {
                if self.shift_pressed {
                    b'O'
                } else {
                    b'o'
                }
            }
            0x19 => {
                if self.shift_pressed {
                    b'P'
                } else {
                    b'p'
                }
            }
            0x1A => {
                if self.shift_pressed {
                    b'{'
                } else {
                    b'['
                }
            }
            0x1B => {
                if self.shift_pressed {
                    b'}'
                } else {
                    b']'
                }
            }
            0x1C => b'\n', // Enter
            0x1E => {
                if self.shift_pressed {
                    b'A'
                } else {
                    b'a'
                }
            }
            0x1F => {
                if self.shift_pressed {
                    b'S'
                } else {
                    b's'
                }
            }
            0x20 => {
                if self.shift_pressed {
                    b'D'
                } else {
                    b'd'
                }
            }
            0x21 => {
                if self.shift_pressed {
                    b'F'
                } else {
                    b'f'
                }
            }
            0x22 => {
                if self.shift_pressed {
                    b'G'
                } else {
                    b'g'
                }
            }
            0x23 => {
                if self.shift_pressed {
                    b'H'
                } else {
                    b'h'
                }
            }
            0x24 => {
                if self.shift_pressed {
                    b'J'
                } else {
                    b'j'
                }
            }
            0x25 => {
                if self.shift_pressed {
                    b'K'
                } else {
                    b'k'
                }
            }
            0x26 => {
                if self.shift_pressed {
                    b'L'
                } else {
                    b'l'
                }
            }
            0x27 => {
                if self.shift_pressed {
                    b':'
                } else {
                    b';'
                }
            }
            0x28 => {
                if self.shift_pressed {
                    b'"'
                } else {
                    b'\''
                }
            }
            0x29 => {
                if self.shift_pressed {
                    b'~'
                } else {
                    b'`'
                }
            }
            0x2B => {
                if self.shift_pressed {
                    b'|'
                } else {
                    b'\\'
                }
            }
            0x2C => {
                if self.shift_pressed {
                    b'Z'
                } else {
                    b'z'
                }
            }
            0x2D => {
                if self.shift_pressed {
                    b'X'
                } else {
                    b'x'
                }
            }
            0x2E => {
                if self.shift_pressed {
                    b'C'
                } else {
                    b'c'
                }
            }
            0x2F => {
                if self.shift_pressed {
                    b'V'
                } else {
                    b'v'
                }
            }
            0x30 => {
                if self.shift_pressed {
                    b'B'
                } else {
                    b'b'
                }
            }
            0x31 => {
                if self.shift_pressed {
                    b'N'
                } else {
                    b'n'
                }
            }
            0x32 => {
                if self.shift_pressed {
                    b'M'
                } else {
                    b'm'
                }
            }
            0x33 => {
                if self.shift_pressed {
                    b'<'
                } else {
                    b','
                }
            }
            0x34 => {
                if self.shift_pressed {
                    b'>'
                } else {
                    b'.'
                }
            }
            0x35 => {
                if self.shift_pressed {
                    b'?'
                } else {
                    b'/'
                }
            }
            0x39 => b' ', // Spacebar
            _ => 0,
        };

        if ascii_byte != 0 {
            self.handle_keystroke(ascii_byte);
        }
    }
    /// Safe initialization binding the custom double-buffered engine
    pub unsafe fn new(engine: RawEngine) -> Self {
        Self {
            engine,
            history: [LogLine::default(); MAX_HISTORY_LINES],
            history_head: 0,
            history_count: 0,
            cmd_buffer: [0; MAX_COMMAND_LENGTH],
            cmd_len: 0,
            shift_pressed: false,
            is_e0: false,
            scroll_offset: 0,
        }
    }

    /// Appends a new message directly to the scrolling Kernel Output history log tracker
    pub fn log_kernel_output(&mut self, text: &str, color: ConsoleColor) {
        self.scroll_offset = 0; // Automatically snap back to bottom on new diagnostic printouts
        let mut current_line = LogLine::default();
        current_line.color = color;

        for byte in text.bytes() {
            // Check for explicit newlines to break strings across lines
            if byte == b'\n' || current_line.len >= MAX_LINE_LENGTH {
                self.push_history_line(current_line);
                current_line = LogLine::default();
                current_line.color = color;
                if byte == b'\n' {
                    continue;
                }
            }
            current_line.bytes[current_line.len] = byte;
            current_line.len += 1;
        }

        if current_line.len > 0 {
            self.push_history_line(current_line);
        }
    }

    /// Internal wrapper to handle ring-buffer cursor wrapping for scrolling lines
    fn push_history_line(&mut self, line: LogLine) {
        self.history[self.history_head] = line;
        self.history_head = (self.history_head + 1) % MAX_HISTORY_LINES;
        if self.history_count < MAX_HISTORY_LINES {
            self.history_count += 1;
        }
    }

    /// Keystroke Hook Vector: Feed physical PS/2 character bytes straight into this evaluator
    pub fn handle_keystroke(&mut self, ascii: u8) {
        match ascii {
            b'\n' | b'\r' => {
                // Execute command on Enter keypress
                self.execute_command();
                self.cmd_len = 0; // Clear input prompt buffer
            }
            8 => {
                // Handle Backspace deletion safely
                if self.cmd_len > 0 {
                    self.cmd_len -= 1;
                }
            }
            _ => {
                // Append key code to string matrix buffer if space allows
                if self.cmd_len < MAX_COMMAND_LENGTH {
                    self.cmd_buffer[self.cmd_len] = ascii;
                    self.cmd_len += 1;
                }
            }
        }
    }

    pub fn push_char(&mut self, ascii: u8) {
        if self.cmd_len < MAX_COMMAND_LENGTH {
            self.cmd_buffer[self.cmd_len] = ascii;
            self.cmd_len += 1;
        }
    }

    pub fn pop_char(&mut self) {
        if self.cmd_len > 0 {
            self.cmd_len -= 1;
        }
    }

    pub fn clear_command(&mut self) {
        self.cmd_len = 0;
    }

    pub fn get_command(&self) -> Option<&str> {
        if self.cmd_len > 0 {
            core::str::from_utf8(&self.cmd_buffer[..self.cmd_len]).ok()
        } else {
            None
        }
    }

    /// Local command router that analyzes input strings and provides GDB-like inspection utilities
    fn execute_command(&mut self) {
        if self.cmd_len == 0 {
            return;
        }

        // Copy command array onto the stack to free up the 'self' borrow immediately
        let mut local_cmd = [0u8; MAX_COMMAND_LENGTH];
        let local_len = self.cmd_len;
        local_cmd[..local_len].copy_from_slice(&self.cmd_buffer[..local_len]);

        let cmd_str = match core::str::from_utf8(&local_cmd[..local_len]) {
            Ok(s) => s.trim(),
            Err(_) => return,
        };

        // Mirror the entered command into the history output layout log
        let mut echo_buf = [0u8; MAX_LINE_LENGTH];
        let prompt_prefix = "(Debug) Fallback >> ";
        let full_len = prompt_prefix.len() + cmd_str.len();
        if full_len < MAX_LINE_LENGTH {
            unsafe {
                core::ptr::copy_nonoverlapping(
                    prompt_prefix.as_ptr(),
                    echo_buf.as_mut_ptr(),
                    prompt_prefix.len(),
                );
                core::ptr::copy_nonoverlapping(
                    cmd_str.as_ptr(),
                    echo_buf.as_mut_ptr().add(prompt_prefix.len()),
                    cmd_str.len(),
                );
            }
            self.push_history_line(LogLine {
                bytes: echo_buf,
                len: full_len,
                color: ConsoleColor(0x89B4FA), // Blue input confirmation color
            });
        }

        // Parsing Command Hooks
        if cmd_str.starts_with("x ") || cmd_str.starts_with("examine ") {
            // Replace the old Vec collect logic with this clean iterator update:
            let mut parts = cmd_str.split_whitespace();
            let _cmd_name = parts.next(); // Skip the command token ("x" or "examine")
            let addr_str = parts.next().unwrap_or(""); // Grab the second token safely

            let parsed_addr = if addr_str.starts_with("0x") || addr_str.starts_with("0X") {
                u64::from_str_radix(&addr_str[2..], 16)
            } else {
                u64::from_str_radix(addr_str, 16)
            };

            match parsed_addr {
                Ok(addr) => {
                    unsafe {
                        let ptr = addr as *const u64;
                        // Safe architectural boundary protection
                        let val = *ptr;

                        // Custom numeric hexadecimal string printer utility sequence
                        let mut hex_out = [0u8; MAX_LINE_LENGTH];
                        let msg_bytes = b"Value at address: 0x";
                        core::ptr::copy_nonoverlapping(
                            msg_bytes.as_ptr(),
                            hex_out.as_mut_ptr(),
                            msg_bytes.len(),
                        );

                        // Basic custom loop format formatting the raw memory bytes to text lines
                        let mut idx = msg_bytes.len();
                        for shift in (0..64).step_by(4).rev() {
                            let nibble = ((val >> shift) & 0xF) as u8;
                            hex_out[idx] = if nibble < 10 {
                                b'0' + nibble
                            } else {
                                b'a' + (nibble - 10)
                            };
                            idx += 1;
                        }

                        self.push_history_line(LogLine {
                            bytes: hex_out,
                            len: idx,
                            color: ConsoleColor::MATRIX_GREEN,
                        });
                    }
                }
                Err(_) => self.log_kernel_output(
                    "Error: Invalid address target format string.",
                    ConsoleColor(0xF38BA8),
                ),
            }
        } else if cmd_str == "help" {
            self.log_kernel_output("Available Commands:\n help               - Display this panel\n x [addr]           - Examine 64-bit value at physical address\n clear              - Flush kernel history lines", ConsoleColor::MATRIX_GREEN);
        } else if cmd_str == "clear" {
            self.history_count = 0;
            self.history_head = 0;
        } else {
            self.log_kernel_output(
                "Unknown debug context sequence. Type 'help' for instructions.",
                ConsoleColor(0xF38BA8),
            );
        }
    }

    /// Master asynchronous-ready frame layout builder loop.
    /// This recalculates the layout topology inside your software back buffer.
    pub fn update_display(&mut self) {
        // Sleek dark slate theme background color (0x0F0F16)
        self.engine.clear_back_buffer(ConsoleColor(0x0F0F16));

        let header_layout = TextLayout {
            scale: 2,
            margin_x: 2,
            margin_y: 6,
        };
        let standard_layout = TextLayout {
            scale: 1,
            margin_x: 1,
            margin_y: 4,
        };

        let height = self.engine.screen_height;

        // 1. Header Zone
        self.engine.write_raw_string_pixels(
            20,
            10,
            "==================================================================",
            ConsoleColor(0x313244),
            ConsoleColor(0x0F0F16),
        );
        self.engine.write_raw_string_pixels(
            20,
            30,
            " EMURU PANIC FALLBACK DIAGNOSTIC SYSTEM",
            ConsoleColor::WHITE,
            ConsoleColor(0x0F0F16),
        );
        self.engine.write_raw_string_pixels(
            20,
            50,
            "==================================================================",
            ConsoleColor(0x313244),
            ConsoleColor(0x0F0F16),
        );

        // 2. Scrolling Logs Loop (viewport calculated from screen height)
        let log_area_height = if height > 160 { height - 160 } else { 200 };
        let max_visible_lines = log_area_height / 18;

        let visible_count = core::cmp::min(self.history_count, max_visible_lines);
        let max_scroll = if self.history_count > visible_count {
            self.history_count - visible_count
        } else {
            0
        };
        self.scroll_offset = core::cmp::min(self.scroll_offset, max_scroll);

        let start_logical_idx = self.history_count - visible_count - self.scroll_offset;
        let mut print_row_offset_y = 75;

        for i in 0..visible_count {
            let logical_idx = start_logical_idx + i;
            let physical_idx = if self.history_count == MAX_HISTORY_LINES {
                (self.history_head + logical_idx) % MAX_HISTORY_LINES
            } else {
                logical_idx
            };

            let log_line = &self.history[physical_idx];
            if let Ok(s) = core::str::from_utf8(&log_line.bytes[..log_line.len]) {
                let mut current_x = 20;
                for byte in s.bytes() {
                    current_x += self.engine.draw_char_dynamic(
                        current_x,
                        print_row_offset_y,
                        byte,
                        log_line.color,
                        ConsoleColor(0x0F0F16),
                        standard_layout,
                    );
                }
            }
            print_row_offset_y += 18;
        }

        // 3. Status Bar / Scroll Indicator
        let status_y = height - 70;
        let scroll_indicator = if max_scroll > 0 {
            if self.scroll_offset == max_scroll {
                " [SCROLL: TOP] "
            } else if self.scroll_offset == 0 {
                " [SCROLL: BOTTOM] "
            } else {
                " [SCROLL: ACTIVE] "
            }
        } else {
            ""
        };

        // Write divider
        self.engine.write_raw_string_pixels(
            20,
            status_y,
            "____________________________________________________________________________",
            ConsoleColor(0x313244),
            ConsoleColor(0x0F0F16),
        );

        // Write scroll status indicator right aligned if space allows
        if scroll_indicator.len() > 0 {
            self.engine.write_raw_string_pixels(
                20,
                status_y + 10,
                scroll_indicator,
                ConsoleColor(0xA6E3A1),
                ConsoleColor(0x0F0F16),
            );
        }

        // 4. Prompt Stream
        let prompt_y = height - 40;
        let prompt_str = "Fallback >> ";
        let mut prompt_x = 20;

        for byte in prompt_str.bytes() {
            prompt_x += self.engine.draw_char_dynamic(
                prompt_x,
                prompt_y,
                byte,
                ConsoleColor(0xF9E2AF),
                ConsoleColor(0x0F0F16),
                header_layout,
            );
        }

        if let Ok(user_input_str) = core::str::from_utf8(&self.cmd_buffer[..self.cmd_len]) {
            for byte in user_input_str.bytes() {
                prompt_x += self.engine.draw_char_dynamic(
                    prompt_x,
                    prompt_y,
                    byte,
                    ConsoleColor::WHITE,
                    ConsoleColor(0x0F0F16),
                    header_layout,
                );
            }
        }

        // 5. Hardware Commit
        self.engine.commit_frame_to_hardware();
    }
    pub fn poll_keyboard_hardware(&mut self) {
        unsafe {
            // Drain the PS/2 controller buffer completely.
            // Status port 0x64 bit 0 indicates if data is available in port 0x60.
            while (inb(0x64) & 0x01) != 0 {
                let scancode = inb(0x60);

                // 1. Handle extended scancode prefixes.
                // 0xE0 precedes keys like arrows, right Ctrl, right Alt, etc.
                // We skip the prefix so it doesn't get misidentified as a key release.
                if scancode == 0xE0 {
                    continue;
                }

                // 2. Ignore break codes (key releases).
                // Any scancode with the 7th bit set (>= 0x80) means the key was let go.
                if (scancode & 0x80) != 0 {
                    continue;
                }

                // 3. Map the make code to ASCII
                let ascii_byte = match scancode {
                    0x01 => 27,
                    0x02 => b'1',
                    0x03 => b'2',
                    0x04 => b'3',
                    0x05 => b'4',
                    0x06 => b'5',
                    0x07 => b'6',
                    0x08 => b'7',
                    0x09 => b'8',
                    0x0A => b'9',
                    0x0B => b'0',
                    0x0C => b'-',
                    0x0D => b'=',
                    0x0E => 8, // Backspace
                    0x0F => b'\t',
                    0x10 => b'q',
                    0x11 => b'w',
                    0x12 => b'e',
                    0x13 => b'r',
                    0x14 => b't',
                    0x15 => b'y',
                    0x16 => b'u',
                    0x17 => b'i',
                    0x18 => b'o',
                    0x19 => b'p',
                    0x1A => b'[',
                    0x1B => b']',
                    0x1C => b'\n',
                    0x1E => b'a',
                    0x1F => b's',
                    0x20 => b'd',
                    0x21 => b'f',
                    0x22 => b'g',
                    0x23 => b'h',
                    0x24 => b'j',
                    0x25 => b'k',
                    0x26 => b'l',
                    0x27 => b';',
                    0x28 => b'\'',
                    0x29 => b'`',
                    0x2B => b'\\',
                    0x2C => b'z',
                    0x2D => b'x',
                    0x30 => b'c',
                    0x31 => b'v',
                    0x32 => b'b',
                    0x33 => b'n',
                    0x34 => b'm',
                    0x35 => b',',
                    0x36 => b'.',
                    0x37 => b'/',
                    0x39 => b' ',
                    _ => 0,
                };

                if ascii_byte != 0 {
                    self.handle_keystroke(ascii_byte);
                }
            }
        }
    }
}

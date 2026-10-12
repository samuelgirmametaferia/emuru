// fb_console/src/engine.rs

use crate::font::{BASE_FONT_HEIGHT, BASE_FONT_WIDTH, FONT_BITMAPS};

/// Packed 32-bit color format representation (ARGB/RGBA compatible)
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct ConsoleColor(pub u32);

impl ConsoleColor {
    pub const BLACK: Self = Self(0x000000);
    pub const WHITE: Self = Self(0xFFFFFF);
    pub const MATRIX_GREEN: Self = Self(0xA6E3A1);
    pub const PANIC_RED: Self = Self(0x450A0A);
}

/// Layout parameters for drawing text with isolated sizes and padding constraints
#[derive(Copy, Clone, Debug)]
pub struct TextLayout {
    pub scale: usize,    // Multiplier for font size (e.g., 1 = 8x16, 2 = 16x32)
    pub margin_x: usize, // Extra horizontal spacing between characters
    pub margin_y: usize, // Extra vertical spacing below the text row
}

pub struct RawEngine {
    // Hardware destination pointer (32-bit pixel array)
    hw_fb: *mut u32,
    stride: usize,

    pub screen_width: usize,
    pub screen_height: usize,

    // 64-bit Packed Double Buffers (Each u64 holds 2 adjacent 32-bit pixels)
    // Buffer length = (screen_width * screen_height) / 2
    current_frame_u64: &'static mut [u64],
    next_frame_u64: &'static mut [u64],
}

impl RawEngine {
    /// Safe core constructor parsing raw hardware memory configurations.
    /// Because the lazy renderer operates on 64-bit chunks, your pre-allocated
    /// static slices must have a length of exactly `(width * height) / 2`.
    pub unsafe fn new(
        hw_fb: *mut u32,
        width: usize,
        height: usize,
        stride: usize,
        current_buffer_u64: &'static mut [u64],
        next_buffer_u64: &'static mut [u64],
    ) -> Self {
        Self {
            hw_fb,
            stride,
            screen_width: width,
            screen_height: height,
            current_frame_u64: current_buffer_u64,
            next_frame_u64: next_buffer_u64,
        }
    }

    /// Clears the off-screen 64-bit software back buffer by packing two 32-bit colors into each u64 element.
    pub fn clear_back_buffer(&mut self, color: ConsoleColor) {
        // Pack two identical 32-bit color values into one 64-bit variable
        let packed_color = ((color.0 as u64) << 32) | (color.0 as u64);
        for block in self.next_frame_u64.iter_mut() {
            *block = packed_color;
        }
    }

    /// Low-Level Internal Pixel Plotter targeting our 64-bit packed back buffer
    #[inline(always)]
    fn plot_pixel_back_buffer(&mut self, x: usize, y: usize, color: u32) {
        if x >= self.screen_width || y >= self.screen_height {
            return;
        }

        let linear_pixel_index = y * self.screen_width + x;
        let block_index = linear_pixel_index / 2;
        let is_odd_pixel = (linear_pixel_index % 2) != 0;

        if block_index < self.next_frame_u64.len() {
            if is_odd_pixel {
                // Clear high 32 bits, then write new color to high 32 bits
                self.next_frame_u64[block_index] = (self.next_frame_u64[block_index]
                    & 0x00000000FFFFFFFF)
                    | ((color as u64) << 32);
            } else {
                // Clear low 32 bits, then write new color to low 32 bits
                self.next_frame_u64[block_index] =
                    (self.next_frame_u64[block_index] & 0xFFFFFFFF00000000) | (color as u64);
            }
        }
    }

    /// Dynamically sizes and stamps a character at any explicit pixel position.
    /// Returns the total width consumed by this character (including margin) so the caller
    /// knows exactly where to place the next character without risking any overlap.
    pub fn draw_char_dynamic(
        &mut self,
        start_x: usize,
        start_y: usize,
        ascii: u8,
        fg: ConsoleColor,
        bg: ConsoleColor,
        layout: TextLayout,
    ) -> usize {
        // Calculate the runtime target bounding box dimensions
        let scaled_width = BASE_FONT_WIDTH * layout.scale;
        let scaled_height = BASE_FONT_HEIGHT * layout.scale;

        // Bounding check overflow
        if start_x + scaled_width > self.screen_width
            || start_y + scaled_height > self.screen_height
        {
            return scaled_width + layout.margin_x;
        }

        let bitmap = FONT_BITMAPS[ascii as usize];

        // Loop over the source rows of the 8x16 font template
        for src_y in 0..BASE_FONT_HEIGHT {
            let row_data = bitmap[src_y];

            // Scale vertically: repeat each source row 'scale' times on the target canvas
            for step_y in 0..layout.scale {
                let target_y = start_y + (src_y * layout.scale) + step_y;

                // Loop over the source columns of the 8x16 font template
                for src_x in 0..BASE_FONT_WIDTH {
                    let is_fg = (row_data & (0x80 >> src_x)) != 0;
                    let final_color = if is_fg { fg.0 } else { bg.0 };

                    // Scale horizontally: repeat each source pixel 'scale' times on the target canvas
                    for step_x in 0..layout.scale {
                        let target_x = start_x + (src_x * layout.scale) + step_x;
                        self.plot_pixel_back_buffer(target_x, target_y, final_color);
                    }
                }

                // Render the horizontal margin gap space using the background color properties
                for margin_x_idx in 0..layout.margin_x {
                    let target_x = start_x + scaled_width + margin_x_idx;
                    self.plot_pixel_back_buffer(target_x, target_y, bg.0);
                }
            }
        }

        // Render the vertical margin row lines at the bottom of the character bounding box zone
        for margin_y_idx in 0..layout.margin_y {
            let target_y = start_y + scaled_height + margin_y_idx;
            for target_x in start_x..(start_x + scaled_width + layout.margin_x) {
                self.plot_pixel_back_buffer(target_x, target_y, bg.0);
            }
        }

        // Return the exact layout step metric to guarantee no overlaps on sequential calls
        scaled_width + layout.margin_x
    }

    /// High-Speed Lazy Renderer: Scans memory using 64-bit bitwise operations.
    /// Evaluates 2 pixels simultaneously to eliminate identical rendering work before talking to hardware.
    pub fn commit_frame_to_hardware(&mut self) {
        let total_blocks = self.next_frame_u64.len();

        for block_idx in 0..total_blocks {
            let next_val = self.next_frame_u64[block_idx];
            let curr_val = self.current_frame_u64[block_idx];

            // Fast Bitwise Check: If XOR results in non-zero, at least one of the two pixels changed
            if (next_val ^ curr_val) != 0 {
                // Update our current frame tracking snapshot state
                self.current_frame_u64[block_idx] = next_val;

                // Extract both 32-bit pixel values from the 64-bit container block
                let pixel_low = (next_val & 0x00000000FFFFFFFF) as u32;
                let pixel_high = ((next_val >> 32) & 0x00000000FFFFFFFF) as u32;

                // Map the single flat block sequence index back to 2D screen coordinates
                let pixel_index_base = block_idx * 2;

                // First Pixel
                let y0 = pixel_index_base / self.screen_width;
                let x0 = pixel_index_base % self.screen_width;
                unsafe {
                    *self.hw_fb.add(y0 * self.stride + x0) = pixel_low;
                }

                // Second Pixel
                let pixel_index_high = pixel_index_base + 1;
                let y1 = pixel_index_high / self.screen_width;
                let x1 = pixel_index_high % self.screen_width;
                unsafe {
                    // Prevent memory leakage at the odd edge boundary of odd resolution monitors
                    if pixel_index_high < (self.screen_width * self.screen_height) {
                        *self.hw_fb.add(y1 * self.stride + x1) = pixel_high;
                    }
                }
            }
        }
    }

    pub fn write_raw_string_pixels(
        &mut self,
        start_x: usize,
        start_y: usize,
        text: &str,
        fg: ConsoleColor,
        bg: ConsoleColor,
    ) {
        let layout = TextLayout {
            scale: 1,
            margin_x: 0,
            margin_y: 0,
        };
        let mut current_x = start_x;
        for byte in text.bytes() {
            if current_x + BASE_FONT_WIDTH > self.screen_width {
                break;
            }
            self.draw_char_dynamic(current_x, start_y, byte, fg, bg, layout);
            current_x += BASE_FONT_WIDTH;
        }
    }
}

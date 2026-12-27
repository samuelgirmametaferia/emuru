//! Boot splash: a running wolf drawn in ASCII with the terminal font while the
//! system package is installed. Frames are baked by `tools/bake_wolf.py`.
//! Painting goes straight into the display backbuffer, so it needs only the
//! allocator and the basic display, nothing from the scheduler.

use core::sync::atomic::{AtomicU32, Ordering};
use fb_console::font::{FONT_COVERAGE, TERMINAL_FONT_HEIGHT, TERMINAL_FONT_WIDTH};

static FRAMES: &str = include_str!("../assets/wolf.txt");
static TICK: AtomicU32 = AtomicU32::new(0);

const BACKGROUND: u32 = 0x000b_0d10;
const SHADOW: u32 = 0x0080_7b72;
const LIGHT: u32 = 0x00f4_efe3;
const DIM: u32 = 0x007c_858e;
const TRACK: u32 = 0x0022_282e;
const ACCENT: u32 = 0x00d8_a657;
const ACCENT_LIGHT: u32 = 0x00f2_cf8e;
/// Advance the animation once per this many calls to `tick`.
const TICKS_PER_FRAME: u32 = 3;
/// The art's characters from thin to dense; the position picks the shade.
const DENSITY: &[u8] = b"-=+*#";

struct Header {
    cols: usize,
    rows: usize,
    count: usize,
}

fn header() -> Option<(Header, &'static str)> {
    let (first, rest) = FRAMES.split_once('\n')?;
    let mut parts = first
        .split_ascii_whitespace()
        .map(|v| v.parse::<usize>().ok());
    let cols = parts.next()??;
    let rows = parts.next()??;
    let count = parts.next()??;
    Some((Header { cols, rows, count }, rest))
}

/// Mixes `src` over `dst`; `coverage` runs from 0 to 256.
fn blend(dst: u32, src: u32, coverage: u32) -> u32 {
    let mix = |shift: u32| {
        let d = (dst >> shift) & 0xff;
        let s = (src >> shift) & 0xff;
        (d * (256 - coverage) + s * coverage) >> 8
    };
    (mix(16) << 16) | (mix(8) << 8) | mix(0)
}

struct Canvas<'a> {
    pixels: &'a mut [u32],
    width: usize,
    height: usize,
}

impl Canvas<'_> {
    fn plot(&mut self, x: usize, y: usize, color: u32, coverage: u32) {
        if coverage != 0 && x < self.width && y < self.height {
            let at = y * self.width + x;
            self.pixels[at] = blend(self.pixels[at], color, coverage.min(256));
        }
    }

    /// Draws one character, `shrink` times smaller than the 16x32 font. Every
    /// covered font pixel counts, so small text keeps its thin strokes.
    fn glyph(&mut self, x: usize, y: usize, shrink: usize, ch: u8, color: u32) {
        let rows = &FONT_COVERAGE[0][ch as usize];
        let full = (3 * shrink * shrink) as u32;
        for cy in 0..TERMINAL_FONT_HEIGHT / shrink {
            for cx in 0..TERMINAL_FONT_WIDTH / shrink {
                let mut sum = 0;
                for row in &rows[cy * shrink..(cy + 1) * shrink] {
                    for column in cx * shrink..(cx + 1) * shrink {
                        sum += (row >> ((15 - column) * 2)) as u32 & 3;
                    }
                }
                self.plot(x + cx, y + cy, color, sum * 256 / full);
            }
        }
    }

    fn text(&mut self, x: usize, y: usize, shrink: usize, s: &str, color: u32) {
        for (i, ch) in s.bytes().enumerate() {
            if ch != b' ' && ch.is_ascii() {
                self.glyph(x + i * (TERMINAL_FONT_WIDTH / shrink), y, shrink, ch, color);
            }
        }
    }

    /// A bar with round, smoothed ends. `tip` is the colour at the right end.
    fn bar(&mut self, x: usize, y: usize, w: usize, h: usize, color: u32, tip: u32) {
        if w < h {
            return;
        }
        // Distances in 1/16 pixel from the centre line's nearest point.
        let radius = (h * 8) as i64;
        for py in 0..h {
            let dy = (py * 16 + 8) as i64 - radius;
            for px in 0..w {
                let cx = (px * 16 + 8) as i64;
                let dx = cx - cx.clamp(radius, (w * 16) as i64 - radius);
                let distance = ((dx * dx + dy * dy) as u64).isqrt() as i64;
                let coverage = ((radius - distance + 8) * 16).clamp(0, 256) as u32;
                let shade = blend(color, tip, (px * 256 / w) as u32);
                self.plot(x + px, y + py, shade, coverage);
            }
        }
    }
}

/// Paints one step of the run: the wolf, the ground passing under it, the name,
/// the bar (0..=1000) and what is being installed.
fn paint(step: usize, progress: u32, label: &str, full: bool) {
    let Some((head, body)) = header() else { return };
    let frame = step % head.count.max(1);
    crate::display::splash_paint(full, |pixels, width, height| {
        // The wolf takes the font whole where it fits, and half size elsewhere.
        // The words below it stay small except on a 4K screen.
        let shrink = if height >= 1600 { 1 } else { 2 };
        let cell_w = TERMINAL_FONT_WIDTH / shrink;
        let cell_h = TERMINAL_FONT_HEIGHT / shrink;
        let art_shrink = if width >= head.cols * TERMINAL_FONT_WIDTH + 64
            && height >= head.rows * TERMINAL_FONT_HEIGHT + cell_h * 10
        {
            1
        } else {
            2
        };
        let art_cell_w = TERMINAL_FONT_WIDTH / art_shrink;
        let art_cell_h = TERMINAL_FONT_HEIGHT / art_shrink;
        let art_w = head.cols * art_cell_w;
        let art_h = head.rows * art_cell_h;
        let left = width.saturating_sub(art_w) / 2;
        let top = height.saturating_sub(art_h + cell_h * 8) / 2;
        let bottom = (top + art_h + cell_h * 8).min(height);
        pixels[top * width..bottom * width].fill(BACKGROUND);
        let mut canvas = Canvas {
            pixels,
            width,
            height,
        };

        for (row, line) in body
            .lines()
            .skip(frame * head.rows)
            .take(head.rows)
            .enumerate()
        {
            for (column, ch) in line.bytes().enumerate() {
                let Some(density) = DENSITY.iter().position(|d| *d == ch) else {
                    continue;
                };
                let shade = blend(SHADOW, LIGHT, (density * 256 / (DENSITY.len() - 1)) as u32);
                canvas.glyph(
                    left + column * art_cell_w,
                    top + row * art_cell_h,
                    art_shrink,
                    ch,
                    shade,
                );
            }
        }

        // The ground: dashes that move left and fade out towards the edges.
        let ground = top + art_h + cell_h / 2;
        let gap = cell_w * 6;
        let shift = step * cell_w * 2 % gap;
        for x in 0..art_w {
            if (x + shift) % gap < cell_w * 3 {
                let edge = x.min(art_w - 1 - x) * 512 / art_w;
                for line in 0..2 {
                    canvas.plot(left + x, ground + line, SHADOW, edge as u32);
                }
            }
        }

        let centred = |length: usize, cell: usize| width.saturating_sub(length * cell) / 2;
        let title = "E M U R U";
        canvas.text(
            centred(title.len(), cell_w),
            ground + cell_h * 2,
            shrink,
            title,
            LIGHT,
        );

        let bar_w = head.cols * cell_w * 2 / 3;
        let bar_h = (cell_h * 3 / 8).max(4);
        let bar_x = width.saturating_sub(bar_w) / 2;
        let bar_y = ground + cell_h * 4;
        let filled = (bar_w * progress.min(1000) as usize / 1000).max(bar_h);
        canvas.bar(bar_x, bar_y, bar_w, bar_h, TRACK, TRACK);
        canvas.bar(bar_x, bar_y, filled, bar_h, ACCENT, ACCENT_LIGHT);

        // Keep the end of a long path: it holds the file's name.
        let label = label
            .get(label.len().saturating_sub(head.cols)..)
            .unwrap_or("");
        canvas.text(
            centred(label.len(), cell_w),
            bar_y + cell_h * 3 / 2,
            shrink,
            label,
            DIM,
        );
        (top, bottom)
    });
}

/// Called once at the start of a long boot phase.
pub fn begin() {
    TICK.store(0, Ordering::Relaxed);
    paint(0, 0, "", true);
}

/// Called for each unit of boot work; `done` / `total` drive the bar and `label`
/// names the work. The last unit is always painted, so the bar ends full.
pub fn tick(done: usize, total: usize, label: &str) {
    let n = TICK.fetch_add(1, Ordering::Relaxed);
    if n % TICKS_PER_FRAME != 0 && done != total {
        return;
    }
    let progress = (done * 1000).checked_div(total).unwrap_or(0) as u32;
    paint((n / TICKS_PER_FRAME) as usize, progress, label, false);
}

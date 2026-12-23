//! Boot splash: a running wolf drawn in ASCII with the terminal font while the
//! system package is installed. Frames are baked by `tools/bake_wolf.py`.
//! Painting goes straight into the display backbuffer, so it needs only the
//! allocator and the basic display, nothing from the scheduler.

use core::sync::atomic::{AtomicU32, Ordering};
use fb_console::font::{FONT_COVERAGE, TERMINAL_FONT_HEIGHT, TERMINAL_FONT_WIDTH};

static FRAMES: &str = include_str!("../assets/wolf.txt");
static TICK: AtomicU32 = AtomicU32::new(0);

const BACKGROUND: u32 = 0x000b_0d10;
const WOLF: u32 = 0x00e9_e4d8;
const DIM: u32 = 0x0063_6b73;
const ACCENT: u32 = 0x00d8_a657;
/// Advance the animation once per this many calls to `tick`.
const TICKS_PER_FRAME: u32 = 4;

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

fn blend(dst: u32, src: u32, coverage: u32) -> u32 {
    let mix = |shift: u32| {
        let d = (dst >> shift) & 0xff;
        let s = (src >> shift) & 0xff;
        (d * (3 - coverage) + s * coverage) / 3
    };
    (mix(16) << 16) | (mix(8) << 8) | mix(0)
}

/// Draws one character cell, scaled down by `shrink` (1 = native 16x32).
fn glyph(
    buf: &mut [u32],
    stride: usize,
    height: usize,
    x: usize,
    y: usize,
    shrink: usize,
    ch: u8,
    color: u32,
) {
    let rows = &FONT_COVERAGE[0][ch as usize];
    let cell_w = TERMINAL_FONT_WIDTH / shrink;
    let cell_h = TERMINAL_FONT_HEIGHT / shrink;
    for cy in 0..cell_h {
        let py = y + cy;
        if py >= height {
            break;
        }
        let row = rows[cy * shrink];
        for cx in 0..cell_w {
            let coverage = (row >> ((15 - cx * shrink) * 2)) & 3;
            if coverage == 0 || x + cx >= stride {
                continue;
            }
            let at = py * stride + x + cx;
            buf[at] = blend(buf[at], color, coverage);
        }
    }
}

fn text(
    buf: &mut [u32],
    stride: usize,
    height: usize,
    x: usize,
    y: usize,
    shrink: usize,
    s: &str,
    color: u32,
) {
    let cell_w = TERMINAL_FONT_WIDTH / shrink;
    for (i, ch) in s.bytes().enumerate() {
        if ch != b' ' {
            glyph(buf, stride, height, x + i * cell_w, y, shrink, ch, color);
        }
    }
}

/// Paints frame `frame` and a progress bar (0..=1000) and presents it.
fn paint(frame: usize, progress: u32, full: bool) {
    let Some((head, body)) = header() else { return };
    crate::display::splash_paint(full, |buf, width, height| {
        let shrink = if width >= head.cols * TERMINAL_FONT_WIDTH + 64 {
            1
        } else {
            2
        };
        let cell_w = TERMINAL_FONT_WIDTH / shrink;
        let cell_h = TERMINAL_FONT_HEIGHT / shrink;
        let art_w = head.cols * cell_w;
        let art_h = head.rows * cell_h;
        let left = width.saturating_sub(art_w) / 2;
        let top = height.saturating_sub(art_h + cell_h * 5) / 2;
        // Clear only the art band and the caption band after the first paint.
        let band_top = top;
        let band_bottom = (top + art_h + cell_h * 5).min(height);
        for y in band_top..band_bottom {
            buf[y * width..(y + 1) * width].fill(BACKGROUND);
        }
        let lines = body.lines().skip(frame * head.rows).take(head.rows);
        for (row, line) in lines.enumerate() {
            text(
                buf,
                width,
                height,
                left,
                top + row * cell_h,
                shrink,
                line,
                WOLF,
            );
        }
        let caption_y = top + art_h + cell_h;
        let title = "E M U R U";
        let title_x = width.saturating_sub(title.len() * cell_w) / 2;
        text(
            buf, width, height, title_x, caption_y, shrink, title, ACCENT,
        );
        // Progress bar.
        let bar_w = art_w.min(width) / 2;
        let bar_x = (width - bar_w) / 2;
        let bar_y = caption_y + cell_h * 2;
        let filled = bar_w * progress.min(1000) as usize / 1000;
        for y in bar_y..(bar_y + 3).min(height) {
            for x in 0..bar_w {
                buf[y * width + bar_x + x] = if x < filled { ACCENT } else { DIM };
            }
        }
        (band_top, band_bottom)
    });
}

/// Called once at the start of a long boot phase.
pub fn begin() {
    TICK.store(0, Ordering::Relaxed);
    paint(0, 0, true);
}

/// Called for each unit of boot work; `done` / `total` drive the bar.
pub fn tick(done: usize, total: usize) {
    let n = TICK.fetch_add(1, Ordering::Relaxed);
    if n % TICKS_PER_FRAME != 0 {
        return;
    }
    let Some((head, _)) = header() else { return };
    let frame = (n / TICKS_PER_FRAME) as usize % head.count;
    let progress = if total == 0 {
        0
    } else {
        (done * 1000 / total) as u32
    };
    paint(frame, progress, false);
}

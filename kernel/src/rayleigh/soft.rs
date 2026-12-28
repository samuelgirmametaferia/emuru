//! Software Rayleigh backend: executes the built-in pipeline set on the CPU.
//!
//! A submission is first recorded in full (`record`), so a bad command leaves
//! nothing half drawn, and then rasterised tile by tile (`frame`). A tile
//! whose commands and sources are the same as last time is not drawn again,
//! and only tiles that were drawn are copied to the screen. Programs keep
//! redrawing whole frames, as they do for a GPU; an idle desktop costs a few
//! hashes and a moving pointer a few small tiles.
//!
//! The 2D pipelines use integers only per pixel. Floating point is used to set
//! up primitives and to light 3D meshes.

mod frame;
mod mesh;
mod raster;
mod record;

use super::{State, FORMAT_DEPTH, FORMAT_R8, FORMAT_RGBA8};
use crate::usr::{SharedBuffer, ERR_NOMEM};
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU64, Ordering};

pub use record::supports;

/// Side of a damage tile in pixels.
const TILE: usize = 32;

/// Orders every content change, so "newer than" is one comparison.
static CLOCK: AtomicU64 = AtomicU64::new(1);

fn tick() -> u64 {
    CLOCK.fetch_add(1, Ordering::Relaxed)
}

pub fn worker_count() -> usize {
    (0..crate::scheduler::percpu::MAX_CPUS)
        .filter(|cpu| crate::scheduler::percpu::is_cpu_online(*cpu))
        .count()
        .max(1)
}

fn filled<T: Clone>(count: usize, value: T) -> Result<Vec<T>, u64> {
    let mut buffer = Vec::new();
    buffer.try_reserve_exact(count).map_err(|_| ERR_NOMEM)?;
    buffer.resize(count, value);
    Ok(buffer)
}

enum Texels {
    /// 0xAARRGGBB whatever the image's format, so sampling has one layout.
    Color(Vec<u32>),
    Mask(Vec<u8>),
    Depth(Vec<f32>),
}

/// The kernel's own copy of an image: what a GPU would hold in video memory.
/// The CPU mapping is separate and reaches it through upload and download.
pub struct Surface {
    width: usize,
    height: usize,
    texels: Texels,
    /// Per tile: when its pixels last changed.
    stamps: Vec<u64>,
    /// Per tile: hash of the commands that produced it, 0 if unknown.
    hashes: Vec<u64>,
    /// Everything up to this stamp is already on screen.
    presented: u64,
}

fn swap_red_blue(color: u32) -> u32 {
    (color & 0xff00_ff00) | (color >> 16 & 0xff) | (color & 0xff) << 16
}

impl Surface {
    pub fn new(format: u32, width: u32, height: u32) -> Result<Self, u64> {
        let (width, height) = (width as usize, height as usize);
        let count = width * height;
        let texels = match format {
            FORMAT_R8 => Texels::Mask(filled(count, 0)?),
            FORMAT_DEPTH => Texels::Depth(filled(count, 1.0)?),
            _ => Texels::Color(filled(count, 0)?),
        };
        let tiles = width.div_ceil(TILE) * height.div_ceil(TILE);
        Ok(Self {
            width,
            height,
            texels,
            stamps: filled(tiles, tick())?,
            hashes: filled(tiles, 0)?,
            presented: 0,
        })
    }

    fn columns(&self) -> usize {
        self.width.div_ceil(TILE)
    }

    /// Newest change among the tiles covering a clamped texel rectangle.
    fn newest(&self, x0: usize, y0: usize, x1: usize, y1: usize) -> u64 {
        let mut newest = 0;
        for row in y0 / TILE..=y1 / TILE {
            let base = row * self.columns();
            for stamp in &self.stamps[base + x0 / TILE..=base + x1 / TILE] {
                newest = newest.max(*stamp);
            }
        }
        newest
    }

    fn touch(&mut self, tile: usize, stamp: u64) {
        self.stamps[tile] = stamp;
        self.hashes[tile] = 0;
    }

    /// Copies a region of the CPU mapping in. Tiles that did not actually
    /// change keep their stamp, so an app that uploads its whole canvas for a
    /// small stroke still only repaints the stroke.
    pub fn upload(
        &mut self,
        backing: &SharedBuffer,
        format: u32,
        x: usize,
        y: usize,
        w: usize,
        h: usize,
    ) {
        let stamp = tick();
        let (x1, y1) = ((x + w).min(self.width), (y + h).min(self.height));
        let columns = self.columns();
        let width = self.width;
        let mut bytes = [0u8; TILE * 4];
        for row in y..y1 {
            let mut at = x;
            while at < x1 {
                let run = (TILE - at % TILE).min(x1 - at);
                let tile = row / TILE * columns + at / TILE;
                let offset = row * width + at;
                let mut changed = false;
                match &mut self.texels {
                    Texels::Mask(texels) => {
                        backing.read(offset as u64, &mut bytes[..run]);
                        let target = &mut texels[offset..offset + run];
                        if target != &bytes[..run] {
                            target.copy_from_slice(&bytes[..run]);
                            changed = true;
                        }
                    }
                    Texels::Color(texels) => {
                        backing.read(offset as u64 * 4, &mut bytes[..run * 4]);
                        for (texel, raw) in texels[offset..offset + run]
                            .iter_mut()
                            .zip(bytes.chunks_exact(4))
                        {
                            let mut value = u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]);
                            if format == FORMAT_RGBA8 {
                                value = swap_red_blue(value);
                            }
                            changed |= *texel != value;
                            *texel = value;
                        }
                    }
                    Texels::Depth(_) => {}
                }
                if changed {
                    self.touch(tile, stamp);
                }
                at += run;
            }
        }
    }

    pub fn download(
        &self,
        backing: &SharedBuffer,
        format: u32,
        x: usize,
        y: usize,
        w: usize,
        h: usize,
    ) {
        let (x1, y1) = ((x + w).min(self.width), (y + h).min(self.height));
        for row in y..y1 {
            let mut at = x;
            while at < x1 {
                let run = TILE.min(x1 - at);
                let offset = row * self.width + at;
                match &self.texels {
                    Texels::Mask(texels) => {
                        backing.write(offset as u64, &texels[offset..offset + run])
                    }
                    Texels::Color(texels) => {
                        let mut bytes = [0u8; TILE * 4];
                        for (raw, texel) in bytes
                            .chunks_exact_mut(4)
                            .zip(&texels[offset..offset + run])
                        {
                            let value = if format == FORMAT_RGBA8 {
                                swap_red_blue(*texel)
                            } else {
                                *texel
                            };
                            raw.copy_from_slice(&value.to_le_bytes());
                        }
                        backing.write(offset as u64 * 4, &bytes[..run * 4]);
                    }
                    Texels::Depth(_) => {}
                }
                at += run;
            }
        }
    }

    /// Puts what changed since the last call on the screen.
    pub fn present(&mut self) {
        let since = self.presented;
        self.presented = tick();
        let Texels::Color(pixels) = &self.texels else {
            return;
        };
        // Horizontal runs of changed tiles; a run that sits exactly under the
        // previous row's run grows it downwards instead.
        let mut rects: Vec<(usize, usize, usize, usize)> = Vec::new();
        let columns = self.columns();
        for (row, stamps) in self.stamps.chunks(columns).enumerate() {
            let mut column = 0;
            while column < columns {
                if stamps[column] <= since {
                    column += 1;
                    continue;
                }
                let start = column;
                while column < columns && stamps[column] > since {
                    column += 1;
                }
                let x = start * TILE;
                let width = (column * TILE).min(self.width) - x;
                let y = row * TILE;
                let height = TILE.min(self.height - y);
                match rects
                    .iter_mut()
                    .find(|r| r.0 == x && r.2 == width && r.1 + r.3 == y)
                {
                    Some(rect) => rect.3 += height,
                    None => rects.push((x, y, width, height)),
                }
            }
        }
        if !rects.is_empty() {
            // The first frame of a new image replaces whatever the screen shows.
            crate::display::present_damage(pixels, self.width, self.height, &rects, since == 0);
        }
    }
}

pub(super) fn execute(state: &mut State, pid: u64, words: &[u32]) -> Result<u64, u64> {
    // Primitive setup uses floating point on numbers a program chose. Run it
    // with every SSE exception masked, whatever the program left in MXCSR.
    let masked: u32 = 0x1f80;
    let mut saved: u32 = 0;
    unsafe {
        core::arch::asm!("stmxcsr [{0}]", "ldmxcsr [{1}]",
                         in(reg) &mut saved, in(reg) &masked, options(nostack));
    }
    let result = record::record(state, pid, words).and_then(|recording| {
        for op in &recording.ops {
            frame::run(state, op)?;
        }
        state.stats.draws += recording.draws;
        state.stats.vertices += recording.vertices;
        state.stats.bytes_streamed += recording.streamed;
        Ok(recording.commands)
    });
    unsafe {
        core::arch::asm!("ldmxcsr [{0}]", in(reg) &saved, options(nostack));
    }
    result
}

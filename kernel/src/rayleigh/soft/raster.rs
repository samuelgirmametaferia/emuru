//! 2D primitives and their span loops. Positions are whole pixels, everything
//! that varies across a primitive is 16.16 fixed point sampled at pixel
//! centres, and colours are 0xAARRGGBB.

use super::{Surface, Texels};
use crate::rayleigh::{BLEND_ADDITIVE, BLEND_ALPHA, BLEND_PREMULTIPLIED};

/// A value that is linear over the screen: `c` at pixel (0, 0).
#[derive(Clone, Copy, Default)]
pub struct Plane {
    pub c: i64,
    pub dx: i64,
    pub dy: i64,
}

impl Plane {
    #[inline]
    pub fn at(&self, x: i32, y: i32) -> i64 {
        self.c + self.dx * x as i64 + self.dy * y as i64
    }
}

/// Inside where `a * x + b * y + c >= 0`; `c` already carries the fill rule.
#[derive(Clone, Copy)]
pub struct Edge {
    pub a: i64,
    pub b: i64,
    pub c: i64,
}

#[derive(Clone, Copy)]
pub enum Kind {
    Solid,
    /// Rounded rectangle, in 1/256 pixel: half extents less the radius, the
    /// radius and the width of the soft edge. u and v are the pixel's position
    /// relative to the centre.
    Sdf {
        hx: i64,
        hy: i64,
        radius: i64,
        soft: i64,
    },
    /// u and v are texel coordinates.
    Texture(Sampler),
    Mask(Sampler),
    /// Distance field text: coverage = sat((t - centre) * sharp + 0.5).
    Text {
        sampler: Sampler,
        sharp: i64,
        centre: i64,
    },
    /// Index into the pass's mesh triangles.
    Mesh(u32),
}

#[derive(Clone, Copy)]
pub struct Sampler {
    pub image: u32,
    pub linear: bool,
    pub repeat: bool,
}

#[derive(Clone, Copy)]
pub struct Prim {
    /// Pixel bounds, already clipped to the scissor, viewport and target.
    pub x0: i32,
    pub y0: i32,
    pub x1: i32,
    pub y1: i32,
    /// Triangle edges; rectangles fill their bounds and have none.
    pub edges: Option<[Edge; 3]>,
    pub u: Plane,
    pub v: Plane,
    pub color: u32,
    /// Index of the colour's a, r, g, b planes when it varies.
    pub shade: Option<u32>,
    pub blend: u32,
    pub kind: Kind,
}

impl Prim {
    /// The covered pixels of row `y` within `[from, to)`.
    pub fn span(&self, y: i32, from: i32, to: i32) -> (i32, i32) {
        let (mut from, mut to) = (from.max(self.x0) as i64, to.min(self.x1) as i64);
        if let Some(edges) = &self.edges {
            for edge in edges {
                let rest = edge.b * y as i64 + edge.c;
                if edge.a > 0 {
                    from = from.max((-rest + edge.a - 1).div_euclid(edge.a));
                } else if edge.a < 0 {
                    to = to.min(rest.div_euclid(-edge.a) + 1);
                } else if rest < 0 {
                    return (0, 0);
                }
            }
        }
        if from < to {
            (from as i32, to as i32)
        } else {
            (0, 0)
        }
    }

    /// True if the primitive replaces every pixel of the rectangle, so that
    /// whatever was drawn there before it can be skipped.
    pub fn hides(&self, x0: i32, y0: i32, x1: i32, y1: i32) -> bool {
        if self.edges.is_some()
            || self.shade.is_some()
            || self.x0 > x0
            || self.y0 > y0
            || self.x1 < x1
            || self.y1 < y1
            || (self.blend == BLEND_ALPHA && self.color >> 24 != 255)
            || self.blend == BLEND_ADDITIVE
            || self.blend == BLEND_PREMULTIPLIED
        {
            return false;
        }
        match self.kind {
            Kind::Solid => true,
            Kind::Sdf {
                hx,
                hy,
                radius,
                soft,
            } => {
                // The fully covered area is convex: testing corners suffices.
                [(x0, y0), (x1 - 1, y0), (x0, y1 - 1), (x1 - 1, y1 - 1)]
                    .iter()
                    .all(|&(x, y)| {
                        let qx = (self.u.at(x, y) >> 8).abs() - hx;
                        let qy = (self.v.at(x, y) >> 8).abs() - hy;
                        distance(qx, qy, radius) <= -(soft / 2)
                    })
            }
            _ => false,
        }
    }
}

#[inline]
fn distance(qx: i64, qy: i64, radius: i64) -> i64 {
    if qx > 0 && qy > 0 {
        ((qx * qx + qy * qy) as u64).isqrt() as i64 - radius
    } else {
        qx.max(qy) - radius
    }
}

/// a * b / 255, rounded.
#[inline]
pub fn mul(a: u32, b: u32) -> u32 {
    let t = a * b + 128;
    (t + (t >> 8)) >> 8
}

#[inline]
fn modulate(a: u32, b: u32) -> u32 {
    mul(a >> 24, b >> 24) << 24
        | mul(a >> 16 & 255, b >> 16 & 255) << 16
        | mul(a >> 8 & 255, b >> 8 & 255) << 8
        | mul(a & 255, b & 255)
}

/// src * a + dst * (255 - a), two channels per multiplication.
#[inline]
fn mix(dst: u32, src: u32, a: u32) -> u32 {
    let inverse = 255 - a;
    let rb = (src & 0x00ff_00ff) * a + (dst & 0x00ff_00ff) * inverse + 0x0080_0080;
    let rb = (rb + ((rb >> 8) & 0x00ff_00ff)) >> 8 & 0x00ff_00ff;
    let g = ((src >> 8) & 255) * a + ((dst >> 8) & 255) * inverse + 128;
    let g = (g + (g >> 8)) >> 8;
    let alpha = a + mul(dst >> 24, inverse);
    alpha << 24 | rb | g << 8
}

#[inline]
fn add_saturated(a: u32, b: u32) -> u32 {
    let channel = |shift: u32| ((a >> shift & 255) + (b >> shift & 255)).min(255) << shift;
    channel(0) | channel(8) | channel(16) | channel(24)
}

#[inline]
pub fn blend(dst: u32, src: u32, mode: u32) -> u32 {
    let a = src >> 24;
    match mode {
        BLEND_ALPHA => match a {
            255 => src,
            0 => dst,
            _ => mix(dst, src, a),
        },
        BLEND_ADDITIVE => {
            let scaled = a << 24 | mul(src >> 16 & 255, a) << 16
                | mul(src >> 8 & 255, a) << 8
                | mul(src & 255, a);
            add_saturated(dst, scaled)
        }
        BLEND_PREMULTIPLIED => {
            let inverse = 255 - a;
            let kept = mul(dst >> 24, inverse) << 24
                | mul(dst >> 16 & 255, inverse) << 16
                | mul(dst >> 8 & 255, inverse) << 8
                | mul(dst & 255, inverse);
            add_saturated(src, kept)
        }
        _ => src,
    }
}

/// One colour over a run of pixels: the bulk of any desktop.
#[inline]
fn flat(row: &mut [u32], src: u32, mode: u32) {
    let a = src >> 24;
    if mode == BLEND_ALPHA {
        match a {
            255 => row.fill(src),
            0 => {}
            _ => row.iter_mut().for_each(|dst| *dst = mix(*dst, src, a)),
        }
    } else if mode == crate::rayleigh::BLEND_NONE {
        row.fill(src);
    } else {
        row.iter_mut().for_each(|dst| *dst = blend(*dst, src, mode));
    }
}

fn channel_from(planes: &[Plane; 4], x: i32, y: i32) -> u32 {
    let mut color = 0;
    for plane in planes {
        color = color << 8 | ((plane.at(x, y) + 0x8000) >> 16).clamp(0, 255) as u32;
    }
    color
}

/// A primitive's colour along one row.
#[derive(Clone, Copy)]
struct Tint<'a> {
    flat: u32,
    planes: Option<&'a [Plane; 4]>,
    y: i32,
}

impl Tint<'_> {
    #[inline]
    fn at(&self, x: i32) -> u32 {
        match self.planes {
            None => self.flat,
            Some(planes) => channel_from(planes, x, self.y),
        }
    }
}

/// Draws pixels `x..x + row.len()` of row `y`.
pub fn shade(
    prim: &Prim,
    planes: Option<&[Plane; 4]>,
    source: Option<&Surface>,
    row: &mut [u32],
    x: i32,
    y: i32,
) {
    let mut tint = Tint {
        flat: prim.color,
        planes,
        y,
    };
    // A vertical gradient is one colour per row.
    if let Some(planes) = planes {
        if planes.iter().all(|p| p.dx == 0) {
            tint.flat = channel_from(planes, x, y);
            tint.planes = None;
        }
    }
    match prim.kind {
        Kind::Solid => {
            if tint.planes.is_none() {
                flat(row, tint.flat, prim.blend);
            } else {
                for (i, dst) in row.iter_mut().enumerate() {
                    *dst = blend(*dst, tint.at(x + i as i32), prim.blend);
                }
            }
        }
        Kind::Sdf {
            hx,
            hy,
            radius,
            soft,
        } => sdf(prim, tint, (hx, hy, radius, soft), row, x, y),
        Kind::Texture(sampler) => {
            if let Some(source) = source {
                texture(prim, tint, sampler, source, row, x, y);
            }
        }
        Kind::Mask(sampler) => {
            if let Some(source) = source {
                let (mut u, mut v) = (prim.u.at(x, y), prim.v.at(x, y));
                for (i, dst) in row.iter_mut().enumerate() {
                    let coverage = sample(source, sampler, u, v) >> 16 & 255;
                    let color = tint.at(x + i as i32);
                    let src = color & 0x00ff_ffff | mul(color >> 24, coverage) << 24;
                    *dst = blend(*dst, src, prim.blend);
                    u += prim.u.dx;
                    v += prim.v.dx;
                }
            }
        }
        Kind::Text {
            sampler,
            sharp,
            centre,
        } => {
            if let Some(source) = source {
                text(prim, tint, sampler, (sharp, centre), source, row, x, y);
            }
        }
        Kind::Mesh(_) => {}
    }
}

/// How far |u| may reach with the distance to the edge still at most `limit`.
fn reach(qy: i64, limit: i64, hx: i64, radius: i64) -> Option<i64> {
    let s = limit + radius;
    if qy > s {
        return None;
    }
    let qx = if qy > 0 {
        ((s * s - qy * qy) as u64).isqrt() as i64
    } else {
        s
    };
    (hx + qx >= 0).then_some(hx + qx)
}

fn sdf(
    prim: &Prim,
    tint: Tint,
    (hx, hy, radius, soft): (i64, i64, i64, i64),
    row: &mut [u32],
    x: i32,
    y: i32,
) {
    let half = soft / 2;
    let scale = (255i64 << 16) / soft;
    let (mut u, mut v) = (prim.u.at(x, y), prim.v.at(x, y));
    let edge = |dst: &mut u32, i: usize, u: i64, v: i64| {
        let d = distance((u >> 8).abs() - hx, (v >> 8).abs() - hy, radius);
        let coverage = (((half - d) * scale + 0x8000) >> 16).clamp(0, 255) as u32;
        if coverage != 0 {
            let color = tint.at(x + i as i32);
            let src = color & 0x00ff_ffff | mul(color >> 24, coverage) << 24;
            *dst = blend(*dst, src, prim.blend);
        }
    };
    // Upright rectangle drawn one pixel per unit, the usual case: the row has
    // an inner run that is fully covered and needs no per-pixel work.
    if prim.u.dx == 1 << 16 && prim.v.dx == 0 && tint.planes.is_none() {
        let qy = (v >> 8).abs() - hy;
        let Some(outer) = reach(qy, half, hx, radius) else {
            return;
        };
        let start = u >> 8;
        let count = row.len() as i64;
        // First and one-past-last pixel with |start + 256 i| <= limit.
        let range = |limit: i64| {
            let first = (-limit - start + 255).div_euclid(256).clamp(0, count);
            let end = ((limit - start).div_euclid(256) + 1).clamp(first, count);
            (first as usize, end as usize)
        };
        let (from, to) = range(outer);
        let (full_from, full_to) = match reach(qy, -half, hx, radius) {
            Some(inner) => range(inner),
            None => (to, to),
        };
        let full_from = full_from.clamp(from, to);
        let full_to = full_to.clamp(full_from, to);
        for i in (from..full_from).chain(full_to..to) {
            edge(&mut row[i], i, u + ((i as i64) << 16), v);
        }
        flat(&mut row[full_from..full_to], tint.flat, prim.blend);
        return;
    }
    for (i, dst) in row.iter_mut().enumerate() {
        edge(dst, i, u, v);
        u += prim.u.dx;
        v += prim.v.dx;
    }
}

#[inline]
fn wrap(at: i64, size: usize, repeat: bool) -> usize {
    if repeat {
        at.rem_euclid(size as i64) as usize
    } else {
        at.clamp(0, size as i64 - 1) as usize
    }
}

#[inline]
fn fetch(source: &Surface, x: usize, y: usize) -> u32 {
    let at = y * source.width + x;
    match &source.texels {
        Texels::Color(texels) => texels[at],
        Texels::Mask(texels) => texels[at] as u32 * 0x0101_0101,
        Texels::Depth(_) => 0,
    }
}

#[inline]
fn lerp(a: u32, b: u32, f: u32) -> u32 {
    let rb = ((a & 0x00ff_00ff) * (256 - f) + (b & 0x00ff_00ff) * f) >> 8 & 0x00ff_00ff;
    let ag = ((a >> 8 & 0x00ff_00ff) * (256 - f) + (b >> 8 & 0x00ff_00ff) * f) & 0xff00_ff00;
    rb | ag
}

/// For linear filtering u and v are already shifted by half a texel.
#[inline]
fn sample(source: &Surface, sampler: Sampler, u: i64, v: i64) -> u32 {
    let (x, y) = (u >> 16, v >> 16);
    let x0 = wrap(x, source.width, sampler.repeat);
    let y0 = wrap(y, source.height, sampler.repeat);
    if !sampler.linear {
        return fetch(source, x0, y0);
    }
    let (fx, fy) = ((u >> 8) as u32 & 255, (v >> 8) as u32 & 255);
    let x1 = wrap(x + 1, source.width, sampler.repeat);
    let y1 = wrap(y + 1, source.height, sampler.repeat);
    let top = lerp(fetch(source, x0, y0), fetch(source, x1, y0), fx);
    let bottom = lerp(fetch(source, x0, y1), fetch(source, x1, y1), fx);
    lerp(top, bottom, fy)
}

fn texture(
    prim: &Prim,
    tint: Tint,
    sampler: Sampler,
    source: &Surface,
    row: &mut [u32],
    x: i32,
    y: i32,
) {
    let (mut u, mut v) = (prim.u.at(x, y), prim.v.at(x, y));
    let white = tint.planes.is_none() && tint.flat == 0xffff_ffff;
    // Window contents and images at their own size: texels land exactly on
    // pixels, and an opaque run is a plain copy.
    let exact = prim.u.dx == 1 << 16
        && prim.v.dx == 0
        && (!sampler.linear || (u & 0xffff == 0 && v & 0xffff == 0));
    if let (true, true, Texels::Color(texels)) = (exact, white, &source.texels) {
        let (tx, ty) = (u >> 16, v >> 16);
        let inside = tx >= 0
            && ty >= 0
            && (tx as usize + row.len()) <= source.width
            && (ty as usize) < source.height;
        if inside {
            let start = ty as usize * source.width + tx as usize;
            let line = &texels[start..start + row.len()];
            let opaque = line.iter().fold(u32::MAX, |all, texel| all & texel) >> 24 == 255;
            if opaque && prim.blend != BLEND_ADDITIVE {
                row.copy_from_slice(line);
            } else {
                for (dst, texel) in row.iter_mut().zip(line) {
                    *dst = blend(*dst, *texel, prim.blend);
                }
            }
            return;
        }
    }
    for (i, dst) in row.iter_mut().enumerate() {
        let texel = sample(source, sampler, u, v);
        let src = if white {
            texel
        } else {
            modulate(texel, tint.at(x + i as i32))
        };
        *dst = blend(*dst, src, prim.blend);
        u += prim.u.dx;
        v += prim.v.dx;
    }
}

#[allow(clippy::too_many_arguments)]
fn text(
    prim: &Prim,
    tint: Tint,
    sampler: Sampler,
    (sharp, centre): (i64, i64),
    source: &Surface,
    row: &mut [u32],
    x: i32,
    y: i32,
) {
    let Texels::Mask(texels) = &source.texels else {
        return;
    };
    let (width, height) = (source.width, source.height);
    let (mut u, mut v) = (prim.u.at(x, y), prim.v.at(x, y));
    for (i, dst) in row.iter_mut().enumerate() {
        let (tx, ty) = (u >> 16, v >> 16);
        let x0 = wrap(tx, width, sampler.repeat);
        let y0 = wrap(ty, height, sampler.repeat);
        // The distance in 0..=65280 (255 * 256), keeping the filter's fraction.
        let distance = if sampler.linear {
            let (fx, fy) = ((u >> 8) as u32 & 255, (v >> 8) as u32 & 255);
            let x1 = wrap(tx + 1, width, sampler.repeat);
            let y1 = wrap(ty + 1, height, sampler.repeat);
            let (above, below) = (y0 * width, y1 * width);
            let top = texels[above + x0] as u32 * (256 - fx) + texels[above + x1] as u32 * fx;
            let bottom = texels[below + x0] as u32 * (256 - fx) + texels[below + x1] as u32 * fx;
            (top * (256 - fy) + bottom * fy) >> 8
        } else {
            texels[y0 * width + x0] as u32 * 256
        };
        let coverage = ((((distance as i64 - centre) * sharp) >> 16) + 128).clamp(0, 255) as u32;
        if coverage != 0 {
            let color = tint.at(x + i as i32);
            let src = color & 0x00ff_ffff | mul(color >> 24, coverage) << 24;
            *dst = blend(*dst, src, prim.blend);
        }
        u += prim.u.dx;
        v += prim.v.dx;
    }
}

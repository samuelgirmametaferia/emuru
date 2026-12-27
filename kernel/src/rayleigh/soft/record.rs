//! Command stream to draw list. Everything a program names or counts is
//! checked here; rasterisation only ever sees primitives that are already
//! clipped to images it may touch.

use super::mesh;
use super::raster::{Edge, Kind, Plane, Prim, Sampler};
use crate::rayleigh::*;
use crate::usr::{ERR_INVALID, ERR_NOMEM, ERR_PERM};
use alloc::vec::Vec;

/// Limits on one submission. A desktop frame uses a few thousand primitives
/// and covers its target a handful of times.
const MAX_VERTICES: u64 = 1 << 20;
const MAX_PRIMS: usize = 1 << 17;
const MIN_PIXEL_BUDGET: u64 = 1 << 25;
const PIXEL_BUDGET_LAYERS: u64 = 64;

/// Screen coordinates are clamped to this, far outside any image, so that the
/// integer edge arithmetic cannot overflow.
const FAR: f64 = (1 << 22) as f64;

pub struct Pass {
    pub target: u32,
    pub depth: u32,
    pub clear_color: Option<u32>,
    pub clear_depth: Option<f32>,
    pub prims: Vec<Prim>,
    /// Colour planes of primitives whose colour varies.
    pub planes: Vec<[Plane; 4]>,
    pub meshes: Vec<mesh::Triangle>,
}

pub struct Copy {
    pub source: u32,
    pub destination: u32,
    pub from: (usize, usize),
    pub to: (usize, usize),
    pub size: (usize, usize),
}

pub enum Op {
    Pass(Pass),
    Copy(Copy),
}

#[derive(Default)]
pub struct Recording {
    pub ops: Vec<Op>,
    pub commands: u64,
    pub draws: u64,
    pub vertices: u64,
    pub streamed: u64,
    pixels: u64,
    prims: usize,
}

/// Which vertex and fragment programs have a CPU implementation together.
pub fn supports(vertex: u32, fragment: u32) -> bool {
    match vertex {
        SHADER_VS_2D => matches!(
            fragment,
            SHADER_FS_COLOR
                | SHADER_FS_TEXTURE
                | SHADER_FS_MASK
                | SHADER_FS_SDF
                | SHADER_FS_SDF_TEXT
        ),
        SHADER_VS_MESH => fragment == SHADER_FS_LIT,
        _ => false,
    }
}

#[derive(Clone, core::marker::Copy)]
pub struct Rect {
    pub x0: i32,
    pub y0: i32,
    pub x1: i32,
    pub y1: i32,
}

impl Rect {
    fn intersect(self, other: Rect) -> Rect {
        Rect {
            x0: self.x0.max(other.x0),
            y0: self.y0.max(other.y0),
            x1: self.x1.min(other.x1),
            y1: self.y1.min(other.y1),
        }
    }

    pub fn is_empty(self) -> bool {
        self.x0 >= self.x1 || self.y0 >= self.y1
    }
}

/// Output of the 2D vertex program.
#[derive(Clone, core::marker::Copy, Default, PartialEq)]
struct Vertex {
    x: f64,
    y: f64,
    u: f64,
    v: f64,
    /// a, r, g, b in 0..=255.
    color: [f64; 4],
    params: [f32; 4],
}

/// State carried between commands.
struct Recorder {
    pipeline: Option<Pipeline>,
    vertex_buffer: Option<(u32, u32)>,
    index_buffer: Option<(u32, u32, u32)>,
    texture: Option<(u32, u32)>,
    vertex_constants: [[f32; 4]; 7],
    fragment_constants: [[f32; 4]; 8],
    pass: Option<Pass>,
    size: (u32, u32),
    viewport: [f32; 6],
    scissor: Rect,
}

fn argument(args: &[u32], index: usize) -> u32 {
    args.get(index).copied().unwrap_or(0)
}

/// Nearest integer, halves away from zero; NaN gives 0.
fn round(value: f64) -> i64 {
    if value >= 0.0 {
        (value + 0.5) as i64
    } else {
        (value - 0.5) as i64
    }
}

/// Pixel coordinate in 24.8 fixed point.
fn subpixel(value: f64) -> i64 {
    round(value.clamp(-FAR, FAR) * 256.0)
}

/// First pixel whose centre is at or beyond a 24.8 coordinate.
fn first_pixel(position: i64) -> i32 {
    ((position + 127) >> 8) as i32
}

fn unorm(value: f32) -> u32 {
    (value.clamp(0.0, 1.0) * 255.0 + 0.5) as u32
}

/// Solves for the plane through three values, in 16.16 at pixel centres.
struct Basis {
    x0: f64,
    y0: f64,
    ax: f64,
    ay: f64,
    bx: f64,
    by: f64,
    scale: f64,
}

impl Basis {
    fn new(p: [&Vertex; 3]) -> Option<Self> {
        let (ax, ay) = (p[1].x - p[0].x, p[1].y - p[0].y);
        let (bx, by) = (p[2].x - p[0].x, p[2].y - p[0].y);
        let determinant = ax * by - bx * ay;
        (determinant != 0.0).then(|| Basis {
            x0: p[0].x,
            y0: p[0].y,
            ax,
            ay,
            bx,
            by,
            scale: 1.0 / determinant,
        })
    }

    fn plane(&self, a: f64, b: f64, c: f64) -> Plane {
        let dx = ((b - a) * self.by - (c - a) * self.ay) * self.scale;
        let dy = ((c - a) * self.ax - (b - a) * self.bx) * self.scale;
        let origin = a + dx * (0.5 - self.x0) + dy * (0.5 - self.y0);
        let fixed = |value: f64| round(value.clamp(-1.0e9, 1.0e9) * 65536.0);
        Plane {
            c: fixed(origin),
            dx: fixed(dx),
            dy: fixed(dy),
        }
    }
}

/// Removes the rounding error of float texture coordinates, so that an image
/// drawn at its own size is recognised as exactly one texel per pixel.
fn snap(plane: &mut Plane, dx: i64, dy: i64) {
    if (plane.dx - dx).abs() <= 8 && (plane.dy - dy).abs() <= 8 {
        plane.dx = dx;
        plane.dy = dy;
        let nearest = (plane.c + 0x8000) & !0xffff;
        if (plane.c - nearest).abs() <= 256 {
            plane.c = nearest;
        }
    }
}

/// The two triangles of an upright rectangle with linear attributes, as
/// emitted for every panel, glyph and image: returns its top left, top right,
/// bottom left and bottom right vertices.
fn rectangle(six: &[Vertex; 6]) -> Option<[Vertex; 4]> {
    let mut low = (six[0].x, six[0].y);
    let mut high = low;
    for p in six {
        low = (low.0.min(p.x), low.1.min(p.y));
        high = (high.0.max(p.x), high.1.max(p.y));
    }
    if low.0 >= high.0 || low.1 >= high.1 {
        return None;
    }
    let mut corners: [Option<Vertex>; 4] = [None; 4];
    let mut used = [0u8; 2];
    for (i, p) in six.iter().enumerate() {
        if (p.x != low.0 && p.x != high.0) || (p.y != low.1 && p.y != high.1) {
            return None;
        }
        let corner = (p.x == high.0) as usize | ((p.y == high.1) as usize) << 1;
        if used[i / 3] & 1 << corner != 0 {
            return None;
        }
        used[i / 3] |= 1 << corner;
        match corners[corner] {
            Some(other) if other != *p => return None,
            _ => corners[corner] = Some(*p),
        }
    }
    // Complementary halves: each triangle omits the corner opposite the
    // other's omission.
    let omitted = |mask: u8| (!mask & 0xf).trailing_zeros();
    if omitted(used[0]) != omitted(used[1]) ^ 3 {
        return None;
    }
    let [Some(a), Some(b), Some(c), Some(d)] = corners else {
        return None;
    };
    let linear = |f: fn(&Vertex) -> f64| (f(&a) + f(&d) - f(&b) - f(&c)).abs() < 1.0e-4;
    let flat = linear(|p| p.u)
        && linear(|p| p.v)
        && linear(|p| p.color[0])
        && linear(|p| p.color[1])
        && linear(|p| p.color[2])
        && linear(|p| p.color[3])
        && a.params == b.params
        && a.params == c.params
        && a.params == d.params;
    flat.then_some([a, b, c, d])
}

fn color_of(vertex: &Vertex) -> u32 {
    let byte = |value: f64| round(value).clamp(0, 255) as u32;
    let [a, r, g, b] = vertex.color;
    byte(a) << 24 | byte(r) << 16 | byte(g) << 8 | byte(b)
}

impl Recorder {
    fn clip(&self) -> Rect {
        let [x, y, w, h, ..] = self.viewport;
        self.scissor.intersect(Rect {
            x0: first_pixel(subpixel(x as f64)),
            y0: first_pixel(subpixel(y as f64)),
            x1: first_pixel(subpixel((x + w) as f64)),
            y1: first_pixel(subpixel((y + h) as f64)),
        })
    }

    /// The fragment program for a primitive, converting the vertices' u and v
    /// to the units it samples in.
    fn kind(&self, state: &State, vertices: &mut [Vertex]) -> Option<Kind> {
        let pipeline = self.pipeline?;
        let params = vertices[0].params.map(|p| p as f64);
        if pipeline.builtin_fs == SHADER_FS_COLOR {
            return Some(Kind::Solid);
        }
        if pipeline.builtin_fs == SHADER_FS_SDF {
            let length = |value: f64| subpixel(value.clamp(0.0, 65536.0));
            let [half_width, half_height, radius, soft] = params;
            let radius = length(radius);
            return Some(Kind::Sdf {
                hx: length(half_width) - radius,
                hy: length(half_height) - radius,
                radius,
                soft: length(soft).max(1),
            });
        }
        let (handle, sampler) = self.texture?;
        let image = state.images.get(&handle)?;
        let sampler = Sampler {
            image: handle,
            linear: sampler & SAMPLER_LINEAR != 0,
            repeat: sampler & SAMPLER_REPEAT != 0,
        };
        let shift = if sampler.linear { 0.5 } else { 0.0 };
        for p in vertices.iter_mut() {
            p.u = p.u * image.width as f64 - shift;
            p.v = p.v * image.height as f64 - shift;
        }
        Some(match pipeline.builtin_fs {
            SHADER_FS_TEXTURE => Kind::Texture(sampler),
            SHADER_FS_MASK => Kind::Mask(sampler),
            _ => Kind::Text {
                sampler,
                sharp: round(params[0].clamp(0.0, 4096.0) * 256.0),
                centre: round((0.5 - params[1].clamp(-4.0, 4.0)) * 65280.0),
            },
        })
    }

    fn push(&mut self, out: &mut Recording, prim: Prim) -> Result<(), u64> {
        let Some(pass) = self.pass.as_mut() else {
            return Err(ERR_INVALID);
        };
        out.prims += 1;
        out.pixels += (prim.x1 - prim.x0) as u64 * (prim.y1 - prim.y0) as u64;
        let budget = (PIXEL_BUDGET_LAYERS * self.size.0 as u64 * self.size.1 as u64)
            .max(MIN_PIXEL_BUDGET);
        if out.prims > MAX_PRIMS || out.pixels > budget {
            return Err(ERR_NOMEM);
        }
        pass.prims.try_reserve(1).map_err(|_| ERR_NOMEM)?;
        pass.prims.push(prim);
        Ok(())
    }

    /// Assembles one primitive from 2D vertices: a rectangle when `bounds`
    /// gives its corners, otherwise a triangle.
    fn emit(
        &mut self,
        out: &mut Recording,
        state: &State,
        mut p: [Vertex; 3],
        bounds: Option<Vertex>,
    ) -> Result<(), u64> {
        let Some(pipeline) = self.pipeline else {
            return Err(ERR_INVALID);
        };
        let mut extra = [p[0], p[1], p[2], bounds.unwrap_or(p[2])];
        let Some(kind) = self.kind(state, &mut extra) else {
            return Ok(()); // nothing bound to sample
        };
        p.copy_from_slice(&extra[..3]);
        let x = p.map(|v| subpixel(v.x));
        let y = p.map(|v| subpixel(v.y));
        let mut edges = None;
        let (mut low, mut high) = ((x[0], y[0]), (x[0], y[0]));
        let mut corners = [(x[1], y[1]), (x[2], y[2])];
        if let Some(last) = bounds {
            corners[1] = (subpixel(last.x), subpixel(last.y));
        }
        for (cx, cy) in corners {
            low = (low.0.min(cx), low.1.min(cy));
            high = (high.0.max(cx), high.1.max(cy));
        }
        if bounds.is_none() {
            let area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
            if area == 0
                || (pipeline.cull == CULL_BACK && area < 0)
                || (pipeline.cull == CULL_FRONT && area > 0)
            {
                return Ok(());
            }
            let order = if area > 0 { [0, 1, 2] } else { [0, 2, 1] };
            edges = Some(core::array::from_fn(|i| {
                let (from, to) = (order[i], order[(i + 1) % 3]);
                let (dx, dy) = (x[to] - x[from], y[to] - y[from]);
                let (a, b) = (-dy, dx);
                // Pixels exactly on an edge belong to the triangle only if it
                // is a top or left edge, so shared edges are drawn once.
                let top_left = dy < 0 || (dy == 0 && dx > 0);
                let c = -(a * x[from] + b * y[from]) + 128 * (a + b) - (!top_left) as i64;
                Edge {
                    a: a * 256,
                    b: b * 256,
                    c,
                }
            }));
        }
        let area = Rect {
            x0: first_pixel(low.0),
            y0: first_pixel(low.1),
            x1: first_pixel(high.0),
            y1: first_pixel(high.1),
        }
        .intersect(self.clip());
        if area.is_empty() {
            return Ok(());
        }
        let Some(basis) = Basis::new([&p[0], &p[1], &p[2]]) else {
            return Ok(());
        };
        let mut u = basis.plane(p[0].u, p[1].u, p[2].u);
        let mut v = basis.plane(p[0].v, p[1].v, p[2].v);
        if matches!(kind, Kind::Texture(_) | Kind::Mask(_) | Kind::Sdf { .. }) {
            snap(&mut u, 1 << 16, 0);
            snap(&mut v, 0, 1 << 16);
        }
        let color = color_of(&p[0]);
        let mut shade = None;
        if color_of(&p[1]) != color || color_of(&p[2]) != color {
            let planes: [Plane; 4] =
                core::array::from_fn(|i| basis.plane(p[0].color[i], p[1].color[i], p[2].color[i]));
            let pass = self.pass.as_mut().ok_or(ERR_INVALID)?;
            pass.planes.try_reserve(1).map_err(|_| ERR_NOMEM)?;
            shade = Some(pass.planes.len() as u32);
            pass.planes.push(planes);
        }
        self.push(
            out,
            Prim {
                x0: area.x0,
                y0: area.y0,
                x1: area.x1,
                y1: area.y1,
                edges,
                u,
                v,
                color,
                shade,
                blend: pipeline.blend,
                kind,
            },
        )
    }

    /// Runs the vertex program on vertex `index` of `bytes`.
    fn vertex_2d(&self, bytes: &[u8]) -> Vertex {
        let [position, uv, color, params] = attributes(self.pipeline.as_ref(), bytes);
        let [scale_x, scale_y, offset_x, offset_y] = self.vertex_constants[0];
        let clip_x = position[0] as f64 * scale_x as f64 + offset_x as f64;
        let clip_y = position[1] as f64 * scale_y as f64 + offset_y as f64;
        let [x, y, w, h, ..] = self.viewport.map(|v| v as f64);
        // Coordinates snap to 1/256 pixel, which also absorbs the round trip
        // through clip space.
        let grid = |value: f64| subpixel(value) as f64 / 256.0;
        Vertex {
            x: grid(x + (clip_x + 1.0) * 0.5 * w),
            y: grid(y + (clip_y + 1.0) * 0.5 * h),
            u: uv[0] as f64,
            v: uv[1] as f64,
            color: [
                color[3] as f64 * 255.0,
                color[0] as f64 * 255.0,
                color[1] as f64 * 255.0,
                color[2] as f64 * 255.0,
            ],
            params,
        }
    }

    /// Draws `count` vertices; `fetch` reads the bytes of the i-th one.
    fn draw(
        &mut self,
        out: &mut Recording,
        state: &State,
        count: u32,
        fetch: &dyn Fn(u32, &mut [u8]) -> Result<(), u64>,
    ) -> Result<(), u64> {
        let pipeline = self.pipeline.ok_or(ERR_INVALID)?;
        if self.pass.is_none() || pipeline.stride > 256 {
            return Err(ERR_INVALID);
        }
        out.draws += 1;
        out.vertices += count as u64;
        if out.vertices > MAX_VERTICES {
            return Err(ERR_NOMEM);
        }
        let mut raw = [0u8; 256];
        let raw = &mut raw[..pipeline.stride as usize];
        if pipeline.builtin_vs == SHADER_VS_MESH {
            return self.draw_mesh(out, &pipeline, count, raw, fetch);
        }
        let mut load = |this: &Self, index: u32| -> Result<Vertex, u64> {
            fetch(index, raw)?;
            Ok(this.vertex_2d(raw))
        };
        match pipeline.topology {
            TOPOLOGY_LINES => {
                for line in 0..count / 2 {
                    let a = load(self, line * 2)?;
                    let b = load(self, line * 2 + 1)?;
                    // A one pixel wide quad along the line.
                    let (dx, dy) = (b.x - a.x, b.y - a.y);
                    let (ox, oy) = if dx.abs() >= dy.abs() {
                        (0.0, 0.5)
                    } else {
                        (0.5, 0.0)
                    };
                    let side = |p: Vertex, s: f64| Vertex {
                        x: p.x + s * ox,
                        y: p.y + s * oy,
                        ..p
                    };
                    let (a0, a1, b0, b1) =
                        (side(a, -1.0), side(a, 1.0), side(b, -1.0), side(b, 1.0));
                    self.emit(out, state, [a0, b0, b1], None)?;
                    self.emit(out, state, [a0, b1, a1], None)?;
                }
            }
            TOPOLOGY_TRIANGLE_STRIP => {
                for i in 0..count.saturating_sub(2) {
                    let (first, second) = if i & 1 == 0 {
                        (i, i + 1)
                    } else {
                        (i + 1, i)
                    };
                    let p = [load(self, first)?, load(self, second)?, load(self, i + 2)?];
                    self.emit(out, state, p, None)?;
                }
            }
            _ => {
                let mut i = 0;
                while i + 3 <= count {
                    let mut six = [Vertex::default(); 6];
                    let n = (count - i).min(6) as usize / 3 * 3;
                    for (k, slot) in six[..n].iter_mut().enumerate() {
                        *slot = load(self, i + k as u32)?;
                    }
                    if n == 6 {
                        if let Some([a, b, c, d]) = rectangle(&six) {
                            self.emit(out, state, [a, b, c], Some(d))?;
                            i += 6;
                            continue;
                        }
                    }
                    self.emit(out, state, [six[0], six[1], six[2]], None)?;
                    i += 3;
                }
            }
        }
        Ok(())
    }

    fn draw_mesh(
        &mut self,
        out: &mut Recording,
        pipeline: &Pipeline,
        count: u32,
        raw: &mut [u8],
        fetch: &dyn Fn(u32, &mut [u8]) -> Result<(), u64>,
    ) -> Result<(), u64> {
        let strip = pipeline.topology == TOPOLOGY_TRIANGLE_STRIP;
        let triangles = match pipeline.topology {
            TOPOLOGY_LINES => 0,
            TOPOLOGY_TRIANGLE_STRIP => count.saturating_sub(2),
            _ => count / 3,
        };
        for t in 0..triangles {
            let indices = match (strip, t & 1) {
                (false, _) => [t * 3, t * 3 + 1, t * 3 + 2],
                (true, 0) => [t, t + 1, t + 2],
                (true, _) => [t + 1, t, t + 2],
            };
            let mut corners = [mesh::Corner::default(); 3];
            for (corner, index) in corners.iter_mut().zip(indices) {
                fetch(index, raw)?;
                let [position, normal, color, _] = attributes(Some(pipeline), raw);
                *corner = mesh::transform(&self.vertex_constants, position, normal, color);
            }
            let clip = self.clip();
            let (viewport, light) = (self.viewport, self.fragment_constants);
            let mut result = Ok(());
            mesh::project(
                corners,
                &viewport,
                pipeline,
                &light,
                |triangle, mut prim| {
                    let area = Rect {
                        x0: prim.x0,
                        y0: prim.y0,
                        x1: prim.x1,
                        y1: prim.y1,
                    }
                    .intersect(clip);
                    if result.is_err() || area.is_empty() {
                        return;
                    }
                    (prim.x0, prim.y0, prim.x1, prim.y1) = (area.x0, area.y0, area.x1, area.y1);
                    let Some(pass) = self.pass.as_mut() else {
                        return;
                    };
                    if pass.meshes.try_reserve(1).is_err() {
                        result = Err(ERR_NOMEM);
                        return;
                    }
                    prim.kind = Kind::Mesh(pass.meshes.len() as u32);
                    pass.meshes.push(triangle);
                    result = self.push(out, prim);
                },
            );
            result?;
        }
        Ok(())
    }

    fn finish_pass(&mut self, out: &mut Recording) -> Result<(), u64> {
        if let Some(pass) = self.pass.take() {
            out.ops.try_reserve(1).map_err(|_| ERR_NOMEM)?;
            out.ops.push(Op::Pass(pass));
        }
        Ok(())
    }
}

/// The first four vertex attributes, each widened to four floats.
fn attributes(pipeline: Option<&Pipeline>, bytes: &[u8]) -> [[f32; 4]; 4] {
    let mut out = [[0.0, 0.0, 0.0, 1.0]; 4];
    let Some(pipeline) = pipeline else {
        return out;
    };
    let count = (pipeline.attribute_count as usize).min(4);
    for (slot, attribute) in out.iter_mut().zip(&pipeline.attributes[..count]) {
        let at = attribute.offset as usize;
        // Offsets were checked against the stride when the pipeline was made.
        if attribute.format == ATTR_UNORM8X4 {
            for (value, byte) in slot.iter_mut().zip(bytes.iter().skip(at)) {
                *value = *byte as f32 / 255.0;
            }
        } else {
            for (value, raw) in slot
                .iter_mut()
                .take(attribute.format as usize)
                .zip(bytes.get(at..).unwrap_or(&[]).chunks_exact(4))
            {
                *value = f32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]);
            }
        }
    }
    out
}

fn draw_buffered(
    recorder: &mut Recorder,
    out: &mut Recording,
    state: &State,
    pid: u64,
    first: u32,
    count: u32,
    indexed: Option<i32>,
) -> Result<(), u64> {
    let pipeline = recorder.pipeline.ok_or(ERR_INVALID)?;
    let (handle, base) = recorder.vertex_buffer.ok_or(ERR_INVALID)?;
    let vertices = state.buffers.get(&handle).ok_or(ERR_INVALID)?;
    if vertices.owner != pid {
        return Err(ERR_PERM);
    }
    let indices = match indexed {
        None => None,
        Some(bias) => {
            let (handle, offset, size) = recorder.index_buffer.ok_or(ERR_INVALID)?;
            let buffer = state.buffers.get(&handle).ok_or(ERR_INVALID)?;
            if buffer.owner != pid {
                return Err(ERR_PERM);
            }
            Some((buffer, offset, size, bias))
        }
    };
    let stride = pipeline.stride as u64;
    recorder.draw(out, state, count, &|i, raw| {
        let element = first as u64 + i as u64;
        let number = match &indices {
            None => element,
            Some((buffer, offset, size, bias)) => {
                let at = *offset as u64 + element * *size as u64;
                if at + *size as u64 > buffer.size as u64 {
                    return Err(ERR_INVALID);
                }
                let mut bytes = [0u8; 4];
                buffer.backing.read(at, &mut bytes[..*size as usize]);
                let number = u32::from_le_bytes(bytes) as i64 + *bias as i64;
                u64::try_from(number).map_err(|_| ERR_INVALID)?
            }
        };
        let at = base as u64 + number * stride;
        if at + stride > vertices.size as u64 {
            return Err(ERR_INVALID);
        }
        vertices.backing.read(at, raw);
        Ok(())
    })
}

fn begin_pass(state: &State, pid: u64, args: &[u32]) -> Result<(Pass, (u32, u32)), u64> {
    if args.len() < 8 {
        return Err(ERR_INVALID);
    }
    let color = state.images.get(&args[0]).ok_or(ERR_INVALID)?;
    if color.owner != pid {
        return Err(ERR_PERM);
    }
    if color.usage & USAGE_RENDER == 0 || color.format == FORMAT_DEPTH || color.pixels.is_none() {
        return Err(ERR_INVALID);
    }
    let size = (color.width, color.height);
    if args[1] != 0 {
        let depth = state.images.get(&args[1]).ok_or(ERR_INVALID)?;
        if depth.owner != pid || depth.format != FORMAT_DEPTH || depth.pixels.is_none() {
            return Err(ERR_PERM);
        }
        if depth.width < size.0 || depth.height < size.1 {
            return Err(ERR_INVALID);
        }
    }
    let [r, g, b, a] = [args[3], args[4], args[5], args[6]].map(|v| unorm(f32::from_bits(v)));
    Ok((
        Pass {
            target: args[0],
            depth: args[1],
            clear_color: (args[2] & PASS_CLEAR_COLOR != 0).then_some(a << 24 | r << 16 | g << 8 | b),
            clear_depth: (args[2] & PASS_CLEAR_DEPTH != 0 && args[1] != 0)
                .then(|| f32::from_bits(args[7])),
            prims: Vec::new(),
            planes: Vec::new(),
            meshes: Vec::new(),
        },
        size,
    ))
}

fn copy(state: &State, pid: u64, args: &[u32]) -> Result<Copy, u64> {
    if args.len() < 8 {
        return Err(ERR_INVALID);
    }
    let source = state.images.get(&args[0]).ok_or(ERR_INVALID)?;
    let destination = state.images.get(&args[1]).ok_or(ERR_INVALID)?;
    if source.owner != pid || destination.owner != pid || args[1] == state.display_image {
        return Err(ERR_PERM);
    }
    let (sx, sy, w, h, dx, dy) = (args[2], args[3], args[4], args[5], args[6], args[7]);
    let fits = |start: u32, length: u32, limit: u32| {
        start.checked_add(length).is_some_and(|end| end <= limit)
    };
    if !fits(sx, w, source.width)
        || !fits(sy, h, source.height)
        || !fits(dx, w, destination.width)
        || !fits(dy, h, destination.height)
        || (source.format == FORMAT_R8) != (destination.format == FORMAT_R8)
        || source.format == FORMAT_DEPTH
        || destination.format == FORMAT_DEPTH
    {
        return Err(ERR_INVALID);
    }
    Ok(Copy {
        source: args[0],
        destination: args[1],
        from: (sx as usize, sy as usize),
        to: (dx as usize, dy as usize),
        size: (w as usize, h as usize),
    })
}

pub fn record(state: &State, pid: u64, words: &[u32]) -> Result<Recording, u64> {
    let mut out = Recording::default();
    let mut rec = Recorder {
        pipeline: None,
        vertex_buffer: None,
        index_buffer: None,
        texture: None,
        vertex_constants: [[0.0; 4]; 7],
        fragment_constants: [[0.0; 4]; 8],
        pass: None,
        size: (0, 0),
        viewport: [0.0; 6],
        scissor: Rect {
            x0: 0,
            y0: 0,
            x1: 0,
            y1: 0,
        },
    };
    let mut index = 0usize;
    while index < words.len() {
        let header = words[index];
        let opcode = header & 0xffff;
        let length = (header >> 16) as usize;
        if length == 0 || index + length > words.len() {
            return Err(ERR_INVALID);
        }
        let args = &words[index + 1..index + length];
        out.commands += 1;
        LAST_OPCODE.store(
            opcode | ((out.commands as u32) << 16),
            core::sync::atomic::Ordering::Relaxed,
        );
        let whole = |size: (u32, u32)| Rect {
            x0: 0,
            y0: 0,
            x1: size.0 as i32,
            y1: size.1 as i32,
        };
        match opcode {
            CMD_BEGIN_PASS => {
                rec.finish_pass(&mut out)?;
                let (pass, size) = begin_pass(state, pid, args)?;
                rec.pass = Some(pass);
                rec.size = size;
                rec.viewport = [0.0, 0.0, size.0 as f32, size.1 as f32, 0.0, 1.0];
                rec.scissor = whole(size);
                if rec.pipeline.is_some_and(|p| p.builtin_vs == SHADER_VS_2D) {
                    rec.vertex_constants[0] =
                        [2.0 / size.0 as f32, 2.0 / size.1 as f32, -1.0, -1.0];
                }
            }
            CMD_END_PASS => rec.finish_pass(&mut out)?,
            CMD_VIEWPORT => {
                if args.len() < 6 || rec.pass.is_none() {
                    return Err(ERR_INVALID);
                }
                let viewport: [f32; 6] = core::array::from_fn(|i| f32::from_bits(args[i]));
                if viewport.iter().any(|v| !v.is_finite()) {
                    return Err(ERR_INVALID);
                }
                rec.viewport = viewport;
            }
            CMD_SCISSOR => {
                if args.len() < 4 || rec.pass.is_none() {
                    return Err(ERR_INVALID);
                }
                rec.scissor = if args[2] == 0 || args[3] == 0 {
                    whole(rec.size)
                } else {
                    let (width, height) = rec.size;
                    Rect {
                        x0: args[0].min(width) as i32,
                        y0: args[1].min(height) as i32,
                        x1: args[0].saturating_add(args[2]).min(width) as i32,
                        y1: args[1].saturating_add(args[3]).min(height) as i32,
                    }
                };
            }
            CMD_PIPELINE => {
                let pipeline = *state
                    .pipelines
                    .get(&argument(args, 0))
                    .ok_or(ERR_INVALID)?;
                if pipeline.owner != pid {
                    return Err(ERR_PERM);
                }
                if pipeline.builtin_vs == SHADER_VS_2D && rec.pass.is_some() {
                    let (width, height) = rec.size;
                    rec.vertex_constants[0] =
                        [2.0 / width as f32, 2.0 / height as f32, -1.0, -1.0];
                }
                rec.pipeline = Some(pipeline);
            }
            CMD_VERTEX_BUFFER => {
                let handle = argument(args, 0);
                let buffer = state.buffers.get(&handle).ok_or(ERR_INVALID)?;
                if rec.pipeline.is_none()
                    || buffer.owner != pid
                    || argument(args, 1) >= buffer.size
                {
                    return Err(ERR_PERM);
                }
                rec.vertex_buffer = Some((handle, argument(args, 1)));
            }
            CMD_INDEX_BUFFER => {
                let handle = argument(args, 0);
                let buffer = state.buffers.get(&handle).ok_or(ERR_INVALID)?;
                let size = argument(args, 2);
                if buffer.owner != pid
                    || argument(args, 1) >= buffer.size
                    || !(size == 2 || size == 4)
                {
                    return Err(ERR_PERM);
                }
                rec.index_buffer = Some((handle, argument(args, 1), size));
            }
            CMD_TEXTURE => {
                let slot = argument(args, 0);
                if slot >= 8 {
                    return Err(ERR_INVALID);
                }
                let handle = argument(args, 1);
                let image = state.images.get(&handle).ok_or(ERR_INVALID)?;
                if image.usage & USAGE_SAMPLED == 0 || !state.can_sample(image, pid) {
                    return Err(ERR_PERM);
                }
                if rec.pass.as_ref().is_some_and(|p| p.target == handle) {
                    return Err(ERR_INVALID);
                }
                // The built-in programs read one texture.
                if slot == 0 {
                    rec.texture = Some((handle, argument(args, 2)));
                }
            }
            CMD_CONSTANTS => {
                let stage = argument(args, 0);
                let count = argument(args, 1) as usize;
                if stage > STAGE_FRAGMENT
                    || count == 0
                    || count > MAX_CONSTANTS
                    || args.len() < 2 + count * 4
                {
                    return Err(ERR_INVALID);
                }
                let slots: &mut [[f32; 4]] = if stage == STAGE_VERTEX {
                    &mut rec.vertex_constants
                } else {
                    &mut rec.fragment_constants
                };
                for (slot, values) in slots.iter_mut().zip(args[2..2 + count * 4].chunks_exact(4))
                {
                    *slot = core::array::from_fn(|i| f32::from_bits(values[i]));
                }
            }
            CMD_DRAW => {
                let (first, count) = (argument(args, 0), argument(args, 1));
                draw_buffered(&mut rec, &mut out, state, pid, first, count, None)?;
            }
            CMD_DRAW_INDEXED => {
                let (first, count) = (argument(args, 0), argument(args, 1));
                let bias = Some(argument(args, 2) as i32);
                draw_buffered(&mut rec, &mut out, state, pid, first, count, bias)?;
            }
            CMD_DRAW_INLINE => {
                let pipeline = rec.pipeline.ok_or(ERR_INVALID)?;
                let count = argument(args, 0);
                let stride = pipeline.stride as usize;
                let bytes = count as usize * stride;
                if count == 0 || bytes > MAX_INLINE_BYTES || args.len() < 1 + bytes.div_ceil(4) {
                    return Err(ERR_INVALID);
                }
                out.streamed += bytes as u64;
                let data = &args[1..1 + bytes.div_ceil(4)];
                rec.draw(&mut out, state, count, &|i, raw| {
                    let start = i as usize * stride;
                    for (k, byte) in raw.iter_mut().enumerate() {
                        let at = start + k;
                        *byte = data
                            .get(at / 4)
                            .map_or(0, |word| word.to_le_bytes()[at % 4]);
                    }
                    Ok(())
                })?;
            }
            CMD_COPY => {
                let copy = copy(state, pid, args)?;
                // A copy inside a pass sees what was drawn before it.
                if let Some(pass) = rec.pass.as_mut() {
                    let resumed = Pass {
                        target: pass.target,
                        depth: pass.depth,
                        clear_color: None,
                        clear_depth: None,
                        prims: Vec::new(),
                        planes: Vec::new(),
                        meshes: Vec::new(),
                    };
                    let done = core::mem::replace(pass, resumed);
                    out.ops.try_reserve(1).map_err(|_| ERR_NOMEM)?;
                    out.ops.push(Op::Pass(done));
                }
                out.ops.try_reserve(1).map_err(|_| ERR_NOMEM)?;
                out.ops.push(Op::Copy(copy));
            }
            _ => return Err(ERR_INVALID),
        }
        index += length;
    }
    rec.finish_pass(&mut out)?;
    Ok(out)
}

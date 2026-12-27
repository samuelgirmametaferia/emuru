//! The lit mesh pipeline: the two shader programs written out in Rust. Mesh
//! scenes are rare, so this favours following `shaders.rs` closely over speed.

use super::raster::{blend, Edge, Kind, Plane, Prim};
use crate::rayleigh::{Pipeline, CULL_BACK, CULL_FRONT, DEPTH_NONE, DEPTH_TEST_WRITE};

/// Normal, colour and world position, in that order.
const VARYINGS: usize = 10;

#[derive(Clone, Copy, Default)]
pub struct Corner {
    clip: [f32; 4],
    varying: [f32; VARYINGS],
}

/// A screen triangle; every quantity is `[at pixel (0,0), per x, per y]`.
pub struct Triangle {
    depth: [f32; 3],
    inverse_w: [f32; 3],
    varying: [[f32; 3]; VARYINGS],
    light: [[f32; 4]; 8],
    test: u32,
}

impl Triangle {
    /// Mixes everything that affects the colour into a damage hash.
    pub fn hash(&self, mut mix: impl FnMut(u32)) {
        let planes = self.varying.iter().chain([&self.depth, &self.inverse_w]);
        for value in planes.flatten().chain(self.light.iter().flatten()) {
            mix(value.to_bits());
        }
        mix(self.test);
    }
}

fn dot4(row: &[f32; 4], p: [f32; 3]) -> f32 {
    row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3]
}

/// VS_MESH: constants 0..3 are the model-view-projection rows, 4..6 the
/// model rows.
pub fn transform(c: &[[f32; 4]; 7], position: [f32; 4], normal: [f32; 4], color: [f32; 4]) -> Corner {
    let p = [position[0], position[1], position[2]];
    let mut corner = Corner::default();
    for i in 0..4 {
        corner.clip[i] = dot4(&c[i], p);
    }
    for i in 0..3 {
        let row = &c[4 + i];
        corner.varying[i] = row[0] * normal[0] + row[1] * normal[1] + row[2] * normal[2];
        corner.varying[7 + i] = dot4(row, p);
    }
    corner.varying[3..7].copy_from_slice(&color);
    corner
}

/// Distance inside the near plane (z >= -w), and in front of the eye.
fn inside(c: &Corner) -> f32 {
    (c.clip[2] + c.clip[3]).min(c.clip[3] - 1.0e-5)
}

fn between(a: &Corner, b: &Corner, t: f32) -> Corner {
    let mix = |x: f32, y: f32| x + (y - x) * t;
    Corner {
        clip: core::array::from_fn(|i| mix(a.clip[i], b.clip[i])),
        varying: core::array::from_fn(|i| mix(a.varying[i], b.varying[i])),
    }
}

/// Clips a triangle and hands each resulting screen triangle to `emit`.
pub fn project(
    corners: [Corner; 3],
    viewport: &[f32; 6],
    pipeline: &Pipeline,
    light: &[[f32; 4]; 8],
    mut emit: impl FnMut(Triangle, Prim),
) {
    let mut polygon = [Corner::default(); 4];
    let mut count = 0;
    for i in 0..3 {
        let (a, b) = (&corners[i], &corners[(i + 1) % 3]);
        let (da, db) = (inside(a), inside(b));
        if da >= 0.0 && count < 4 {
            polygon[count] = *a;
            count += 1;
        }
        if (da >= 0.0) != (db >= 0.0) && count < 4 {
            polygon[count] = between(a, b, da / (da - db));
            count += 1;
        }
    }
    for i in 2..count {
        screen(
            [polygon[0], polygon[i - 1], polygon[i]],
            viewport,
            pipeline,
            light,
            &mut emit,
        );
    }
}

fn screen(
    corners: [Corner; 3],
    viewport: &[f32; 6],
    pipeline: &Pipeline,
    light: &[[f32; 4]; 8],
    emit: &mut impl FnMut(Triangle, Prim),
) {
    let [vx, vy, vw, vh, near, far] = *viewport;
    let mut x = [0.0f32; 3];
    let mut y = [0.0f32; 3];
    let mut z = [0.0f32; 3];
    let mut q = [0.0f32; 3];
    for i in 0..3 {
        let [cx, cy, cz, cw] = corners[i].clip;
        q[i] = 1.0 / cw;
        x[i] = (vx + (cx * q[i] + 1.0) * 0.5 * vw).clamp(-65536.0, 65536.0);
        y[i] = (vy + (cy * q[i] + 1.0) * 0.5 * vh).clamp(-65536.0, 65536.0);
        z[i] = near + (cz * q[i] + 1.0) * 0.5 * (far - near);
    }
    let fixed = |v: f32| (v * 256.0) as i64;
    let fx = x.map(fixed);
    let fy = y.map(fixed);
    let area = (fx[1] - fx[0]) * (fy[2] - fy[0]) - (fx[2] - fx[0]) * (fy[1] - fy[0]);
    if area == 0
        || (pipeline.cull == CULL_BACK && area < 0)
        || (pipeline.cull == CULL_FRONT && area > 0)
    {
        return;
    }
    let order = if area > 0 { [0, 1, 2] } else { [0, 2, 1] };
    let edges: [Edge; 3] = core::array::from_fn(|i| {
        let (from, to) = (order[i], order[(i + 1) % 3]);
        let (dx, dy) = (fx[to] - fx[from], fy[to] - fy[from]);
        let (a, b) = (-dy, dx);
        let top_left = dy < 0 || (dy == 0 && dx > 0);
        let c = -(a * fx[from] + b * fy[from]) + 128 * (a + b) - (!top_left) as i64;
        Edge {
            a: a * 256,
            b: b * 256,
            c,
        }
    });
    let (ax, ay) = (x[1] - x[0], y[1] - y[0]);
    let (bx, by) = (x[2] - x[0], y[2] - y[0]);
    let determinant = ax * by - bx * ay;
    if determinant == 0.0 {
        return;
    }
    let plane = |v: [f32; 3]| {
        let dx = ((v[1] - v[0]) * by - (v[2] - v[0]) * ay) / determinant;
        let dy = ((v[2] - v[0]) * ax - (v[1] - v[0]) * bx) / determinant;
        [v[0] + dx * (0.5 - x[0]) + dy * (0.5 - y[0]), dx, dy]
    };
    let triangle = Triangle {
        depth: plane(z),
        inverse_w: plane(q),
        // Divided by w here and multiplied back per pixel: perspective.
        varying: core::array::from_fn(|k| {
            plane([
                corners[0].varying[k] * q[0],
                corners[1].varying[k] * q[1],
                corners[2].varying[k] * q[2],
            ])
        }),
        light: *light,
        test: pipeline.depth,
    };
    let low = |v: [f32; 3]| v[0].min(v[1]).min(v[2]) as i32;
    let high = |v: [f32; 3]| v[0].max(v[1]).max(v[2]) as i32 + 1;
    emit(
        triangle,
        Prim {
            x0: low(x),
            y0: low(y),
            x1: high(x),
            y1: high(y),
            edges: Some(edges),
            u: Plane::default(),
            v: Plane::default(),
            color: 0,
            shade: None,
            blend: pipeline.blend,
            kind: Kind::Mesh(0),
        },
    );
}

fn dot(a: [f32; 3], b: [f32; 3]) -> f32 {
    a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
}

fn normalize(v: [f32; 3]) -> [f32; 3] {
    let length = libm::sqrtf(dot(v, v));
    if length > 0.0 {
        v.map(|c| c / length)
    } else {
        v
    }
}

/// FS_LIT.
fn lit(light: &[[f32; 4]; 8], normal: [f32; 3], albedo: [f32; 4], world: [f32; 3]) -> u32 {
    let row = |i: usize| [light[i][0], light[i][1], light[i][2]];
    let n = normalize(normal);
    let camera = row(4);
    let view = normalize(core::array::from_fn(|i| camera[i] - world[i]));
    let key = row(0);
    let diffuse = dot(n, key).max(0.0);
    let half = normalize(core::array::from_fn(|i| key[i] + view[i]));
    let [specular, shininess, rim_strength, rim_power] = light[6];
    let glint = libm::powf(dot(n, half).max(0.0), shininess) * specular;
    let fill = dot(n, row(2)).max(0.0);
    let rim = libm::powf((1.0 - dot(n, view).max(0.0)).max(0.0), rim_power) * rim_strength;
    let channel = |i: usize| {
        let value = light[5][i] * albedo[i]
            + light[1][i] * diffuse * albedo[i]
            + light[1][i] * glint
            + light[3][i] * fill * albedo[i]
            + light[7][i] * rim;
        (value.clamp(0.0, 1.0) * 255.0 + 0.5) as u32
    };
    let alpha = (albedo[3].clamp(0.0, 1.0) * 255.0 + 0.5) as u32;
    alpha << 24 | channel(0) << 16 | channel(1) << 8 | channel(2)
}

/// Draws pixels `x..x + row.len()` of row `y`, with the same span of the depth
/// buffer when the pass has one.
pub fn shade(
    t: &Triangle,
    mode: u32,
    row: &mut [u32],
    mut depth: Option<&mut [f32]>,
    x: i32,
    y: i32,
) {
    let y = y as f32;
    for (i, pixel) in row.iter_mut().enumerate() {
        let x = (x + i as i32) as f32;
        let at = |p: &[f32; 3]| p[0] + p[1] * x + p[2] * y;
        let z = at(&t.depth);
        if !(0.0..=1.0).contains(&z) {
            continue;
        }
        if t.test != DEPTH_NONE {
            if let Some(depth) = depth.as_deref_mut() {
                if z > depth[i] {
                    continue;
                }
                if t.test == DEPTH_TEST_WRITE {
                    depth[i] = z;
                }
            }
        }
        let w = 1.0 / at(&t.inverse_w);
        let value: [f32; VARYINGS] = core::array::from_fn(|k| at(&t.varying[k]) * w);
        let color = lit(
            &t.light,
            [value[0], value[1], value[2]],
            [value[3], value[4], value[5], value[6]],
            [value[7], value[8], value[9]],
        );
        *pixel = blend(*pixel, color, mode);
    }
}

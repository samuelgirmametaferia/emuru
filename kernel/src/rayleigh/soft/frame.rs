//! Executes recorded passes and copies tile by tile, skipping tiles that would
//! come out as they already are.

use super::raster::{self, Kind, Prim};
use super::record::{Copy, Op, Pass};
use super::{filled, mesh, tick, Surface, Texels, TILE};
use crate::rayleigh::State;
use crate::usr::{ERR_INVALID, ERR_NOMEM};
use alloc::vec::Vec;

pub fn run(state: &mut State, op: &Op) -> Result<(), u64> {
    match op {
        Op::Pass(pass) => run_pass(state, pass),
        Op::Copy(copy) => run_copy(state, copy),
    }
}

fn take(state: &mut State, handle: u32) -> Option<Surface> {
    state.images.get_mut(&handle)?.pixels.take()
}

fn put(state: &mut State, handle: u32, surface: Option<Surface>) {
    if let Some(image) = state.images.get_mut(&handle) {
        image.pixels = surface;
    }
}

/// Which primitives touch each tile, in drawing order: tile `t` owns
/// `items[start[t]..start[t + 1]]`.
struct Bins {
    start: Vec<usize>,
    items: Vec<u32>,
}

fn tiles_of(prim: &Prim, columns: usize) -> impl Iterator<Item = usize> {
    let (x0, x1) = (prim.x0 as usize / TILE, (prim.x1 - 1) as usize / TILE);
    let (y0, y1) = (prim.y0 as usize / TILE, (prim.y1 - 1) as usize / TILE);
    (y0..=y1).flat_map(move |y| (x0..=x1).map(move |x| y * columns + x))
}

fn bin(prims: &[Prim], columns: usize, tiles: usize) -> Result<Bins, u64> {
    let mut start: Vec<usize> = filled(tiles + 1, 0)?;
    for prim in prims {
        for tile in tiles_of(prim, columns) {
            start[tile + 1] += 1;
        }
    }
    for i in 0..tiles {
        start[i + 1] += start[i];
    }
    let mut items = filled(start[tiles], 0)?;
    let mut next = Vec::new();
    next.try_reserve_exact(tiles).map_err(|_| ERR_NOMEM)?;
    next.extend_from_slice(&start[..tiles]);
    for (index, prim) in prims.iter().enumerate() {
        for tile in tiles_of(prim, columns) {
            items[next[tile]] = index as u32;
            next[tile] += 1;
        }
    }
    Ok(Bins { start, items })
}

#[inline]
fn mix(hash: u64, value: u64) -> u64 {
    (hash.rotate_left(23) ^ value).wrapping_mul(0x9e37_79b9_7f4a_7c15)
}

fn sampler_of(kind: &Kind) -> Option<raster::Sampler> {
    match *kind {
        Kind::Texture(s) | Kind::Mask(s) | Kind::Text { sampler: s, .. } => Some(s),
        _ => None,
    }
}

/// Everything about a primitive except the contents of what it samples.
fn identity(pass: &Pass, prim: &Prim) -> u64 {
    let mut hash = 0x243f_6a88_85a3_08d3;
    let mut add = |value: u64| hash = mix(hash, value);
    add((prim.x0 as u64) << 32 | prim.y0 as u64);
    add((prim.x1 as u64) << 32 | prim.y1 as u64);
    add((prim.color as u64) << 32 | prim.blend as u64);
    for edge in prim.edges.iter().flatten() {
        add(edge.a as u64);
        add(edge.b as u64);
        add(edge.c as u64);
    }
    let shade = prim.shade.map(|i| &pass.planes[i as usize]);
    for plane in [&prim.u, &prim.v].into_iter().chain(shade.into_iter().flatten()) {
        add(plane.c as u64);
        add(plane.dx as u64);
        add(plane.dy as u64);
    }
    match prim.kind {
        Kind::Solid => add(1),
        Kind::Sdf {
            hx,
            hy,
            radius,
            soft,
        } => {
            add(2);
            for value in [hx, hy, radius, soft] {
                add(value as u64);
            }
        }
        Kind::Texture(_) => add(3),
        Kind::Mask(_) => add(4),
        Kind::Text { sharp, centre, .. } => {
            add(5);
            add(sharp as u64);
            add(centre as u64);
        }
        Kind::Mesh(i) => {
            add(6);
            pass.meshes[i as usize].hash(|value| add(value as u64));
        }
    }
    if let Some(s) = sampler_of(&prim.kind) {
        add((s.image as u64) << 2 | (s.linear as u64) << 1 | s.repeat as u64);
    }
    hash
}

/// When the texels a primitive reads inside a pixel rectangle last changed.
fn source_stamp(prim: &Prim, source: &Surface, x0: i32, y0: i32, x1: i32, y1: i32) -> u64 {
    let range = |plane: &raster::Plane, size: usize| {
        let corners = [
            plane.at(x0, y0),
            plane.at(x1 - 1, y0),
            plane.at(x0, y1 - 1),
            plane.at(x1 - 1, y1 - 1),
        ];
        let low = corners.iter().copied().min().unwrap_or(0) >> 16;
        // One more texel for the filter's second tap.
        let high = (corners.iter().copied().max().unwrap_or(0) >> 16) + 1;
        if sampler_of(&prim.kind).is_some_and(|s| s.repeat) && (low < 0 || high >= size as i64) {
            return (0, size - 1);
        }
        let limit = size as i64 - 1;
        (low.clamp(0, limit) as usize, high.clamp(0, limit) as usize)
    };
    let (u0, u1) = range(&prim.u, source.width);
    let (v0, v1) = range(&prim.v, source.height);
    source.newest(u0, v0, u1, v1)
}

struct Tile {
    x0: i32,
    y0: i32,
    x1: i32,
    y1: i32,
}

fn draw_tile(
    state: &State,
    pass: &Pass,
    list: &[u32],
    tile: &Tile,
    target: &mut Surface,
    depth: Option<&mut Surface>,
) {
    let width = target.width;
    let Texels::Color(pixels) = &mut target.texels else {
        return;
    };
    let mut depth = depth.and_then(|surface| match &mut surface.texels {
        Texels::Depth(values) => Some((values, surface.width)),
        _ => None,
    });
    if let (Some(value), Some((values, stride))) = (pass.clear_depth, depth.as_mut()) {
        for y in tile.y0..tile.y1 {
            let at = y as usize * *stride;
            values[at + tile.x0 as usize..at + tile.x1 as usize].fill(value);
        }
    }
    // Start at the last primitive that covers the whole tile.
    let hidden = list
        .iter()
        .rposition(|&i| pass.prims[i as usize].hides(tile.x0, tile.y0, tile.x1, tile.y1));
    if let (None, Some(color)) = (hidden, pass.clear_color) {
        for y in tile.y0..tile.y1 {
            let at = y as usize * width;
            pixels[at + tile.x0 as usize..at + tile.x1 as usize].fill(color);
        }
    }
    for &index in &list[hidden.unwrap_or(0)..] {
        let prim = &pass.prims[index as usize];
        let source = sampler_of(&prim.kind)
            .and_then(|s| state.images.get(&s.image))
            .and_then(|image| image.pixels.as_ref());
        let planes = prim.shade.map(|i| &pass.planes[i as usize]);
        for y in tile.y0.max(prim.y0)..tile.y1.min(prim.y1) {
            let (from, to) = prim.span(y, tile.x0, tile.x1);
            if from >= to {
                continue;
            }
            let at = y as usize * width;
            let row = &mut pixels[at + from as usize..at + to as usize];
            if let Kind::Mesh(i) = prim.kind {
                let depth = depth.as_mut().map(|(values, stride)| {
                    let at = y as usize * *stride;
                    &mut values[at + from as usize..at + to as usize]
                });
                mesh::shade(&pass.meshes[i as usize], prim.blend, row, depth, from, y);
            } else {
                raster::shade(prim, planes, source, row, from, y);
            }
        }
    }
}

fn run_pass(state: &mut State, pass: &Pass) -> Result<(), u64> {
    if pass.prims.is_empty() && pass.clear_color.is_none() && pass.clear_depth.is_none() {
        return Ok(());
    }
    let image = state.images.get(&pass.target).ok_or(ERR_INVALID)?;
    let (width, height) = (image.width as usize, image.height as usize);
    let columns = width.div_ceil(TILE);
    let tiles = columns * height.div_ceil(TILE);
    let bins = bin(&pass.prims, columns, tiles)?;
    // A tile can be left alone only if its result depends on nothing that was
    // there before: the colour is cleared, and so is the depth it tests.
    let reusable =
        pass.clear_color.is_some() && (pass.depth == 0 || pass.clear_depth.is_some());
    let mut identities = Vec::new();
    if reusable {
        identities
            .try_reserve_exact(pass.prims.len())
            .map_err(|_| ERR_NOMEM)?;
        identities.extend(pass.prims.iter().map(|prim| identity(pass, prim)));
    }
    let mut target = take(state, pass.target).ok_or(ERR_INVALID)?;
    let mut depth = if pass.depth != 0 {
        take(state, pass.depth)
    } else {
        None
    };
    let stamp = tick();
    for index in 0..tiles {
        let list = &bins.items[bins.start[index]..bins.start[index + 1]];
        if list.is_empty() && pass.clear_color.is_none() && pass.clear_depth.is_none() {
            continue;
        }
        let x0 = index % columns * TILE;
        let y0 = index / columns * TILE;
        let tile = Tile {
            x0: x0 as i32,
            y0: y0 as i32,
            x1: (x0 + TILE).min(width) as i32,
            y1: (y0 + TILE).min(height) as i32,
        };
        let mut hash = 0;
        if reusable {
            hash = mix(
                pass.clear_color.unwrap_or(0) as u64,
                pass.clear_depth.map_or(0, f32::to_bits) as u64,
            );
            for &i in list {
                let prim = &pass.prims[i as usize];
                hash = mix(hash, identities[i as usize]);
                let source = sampler_of(&prim.kind)
                    .and_then(|s| state.images.get(&s.image))
                    .and_then(|image| image.pixels.as_ref());
                if let Some(source) = source {
                    let stamp = source_stamp(
                        prim,
                        source,
                        tile.x0.max(prim.x0),
                        tile.y0.max(prim.y0),
                        tile.x1.min(prim.x1),
                        tile.y1.min(prim.y1),
                    );
                    hash = mix(hash, stamp);
                }
            }
            hash = hash.max(1);
            if target.hashes[index] == hash {
                continue;
            }
        }
        draw_tile(state, pass, list, &tile, &mut target, depth.as_mut());
        target.stamps[index] = stamp;
        target.hashes[index] = hash;
    }
    put(state, pass.target, Some(target));
    if pass.depth != 0 {
        put(state, pass.depth, depth);
    }
    Ok(())
}

fn run_copy(state: &mut State, copy: &Copy) -> Result<(), u64> {
    let ((sx, sy), (dx, dy), (w, h)) = (copy.from, copy.to, copy.size);
    if w == 0 || h == 0 {
        return Ok(());
    }
    // Through a buffer, so that a copy within one image may overlap.
    let source = state
        .images
        .get(&copy.source)
        .and_then(|image| image.pixels.as_ref())
        .ok_or(ERR_INVALID)?;
    let mut colors: Vec<u32> = Vec::new();
    let mut masks: Vec<u8> = Vec::new();
    for row in sy..sy + h {
        let at = row * source.width + sx;
        match &source.texels {
            Texels::Color(texels) => {
                colors.try_reserve(w).map_err(|_| ERR_NOMEM)?;
                colors.extend_from_slice(&texels[at..at + w]);
            }
            Texels::Mask(texels) => {
                masks.try_reserve(w).map_err(|_| ERR_NOMEM)?;
                masks.extend_from_slice(&texels[at..at + w]);
            }
            Texels::Depth(_) => return Err(ERR_INVALID),
        }
    }
    let destination = state
        .images
        .get_mut(&copy.destination)
        .and_then(|image| image.pixels.as_mut())
        .ok_or(ERR_INVALID)?;
    let width = destination.width;
    for row in 0..h {
        let at = (dy + row) * width + dx;
        match &mut destination.texels {
            Texels::Color(texels) => {
                texels[at..at + w].copy_from_slice(&colors[row * w..(row + 1) * w])
            }
            Texels::Mask(texels) => {
                texels[at..at + w].copy_from_slice(&masks[row * w..(row + 1) * w])
            }
            Texels::Depth(_) => return Err(ERR_INVALID),
        }
    }
    let columns = destination.columns();
    let stamp = tick();
    for row in dy / TILE..=(dy + h - 1) / TILE {
        for column in dx / TILE..=(dx + w - 1) / TILE {
            destination.touch(row * columns + column, stamp);
        }
    }
    Ok(())
}

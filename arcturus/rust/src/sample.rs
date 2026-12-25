//! The processor's texture unit: where the texels of 32 lanes are, their filters and levels, and what a program's
//! instructions ask of them. `cpu/sample.cpp` has the C++, and the two answer the same bits for the lanes that ask. The
//! formats in memory are C++'s (`cpu/texture.cpp`), but for those a screen is made of, which [`plain`] reads itself.

use crate::exec::{each, first, Lanes, Slots, ALL, LANES};
use crate::ffi::{ceil, floor, fused, log2, nearest, of_bytes, of_halves, Batch, Four, Places, Plain, Sampler, Texture};
use crate::float::{least, most};
use crate::program::{Op, NONE};

type Row = [u32; LANES];
type Floats = [f32; LANES];
type Whole = [i32; LANES];
/// Four channels.
pub type Texels = [Row; 4];

const ONE: u32 = 1.0f32.to_bits();

// (cpu.hpp: `TexOp`, `TexFlags`)
const BIAS: u32 = 1;
const LEVEL: u32 = 2;
const GRADIENT: u32 = 3;
const FETCH: u32 = 4;
const FETCH_SAMPLE: u32 = 5;
const GATHER: u32 = 6;
const SHADOW: u32 = 1 << 8;
// (core/kernel.hpp: `KernelTextureDim`)
const DIM_2D: u32 = 2;
const DIM_3D: u32 = 3;
const DIM_CUBE: u32 = 4;
// (core/texture.hpp: `TextureType`)
const TYPE_1D: u32 = 0;
const TYPE_1D_ARRAY: u32 = 1;
const TYPE_2D_ARRAY: u32 = 3;
const TYPE_CUBE_ARRAY: u32 = 6;
const TYPE_3D: u32 = 7;
// (core/texture.hpp: `SamplerDesc`)
const NEAREST: u32 = 0;
const LINEAR: u32 = 1;
const CUBIC: u32 = 2;
const TO_BORDER: u32 = 5;

/// Where in the texture each lane looks.
struct Coordinates {
    s: Floats,
    t: Floats,
    /// a 3D texture's depth
    r: Floats,
    /// the slice: a cube's face with its cube
    layer: Whole,
}

#[inline(always)]
fn floats(from: &Lanes) -> Floats {
    from.read().map(f32::from_bits)
}
#[inline(always)]
fn made<T>(f: impl FnMut(usize) -> T) -> [T; LANES] {
    core::array::from_fn(f)
}
/// `v` where an `int` holds it, and what is no number too: a texel at the edge of nowhere.
#[inline(always)]
fn near(v: f32) -> f32 {
    let v = if v > -1.0e9 { v } else { -1.0e9 };
    if v < 1.0e9 { v } else { 1.0e9 }
}
/// `v` held to `low` and `high`: `low` for what is no number.
#[inline(always)]
fn held(v: f32, low: f32, high: f32) -> f32 {
    let v = if v > low { v } else { low };
    if v < high { v } else { high }
}
/// Where between two texels a linear filter stands, in steps of 1/256 as a GPU has it: the whole texel, and the share of the
/// next. (So a picture drawn at its own size reads its texels and no mixture, for all that its coordinates went through a
/// plane's equation and back.)
#[inline(always)]
fn between(u: f32) -> (f32, f32) {
    let whole = floor(u);
    let share = nearest((u - whole) * 256.0) * (1.0 / 256.0);
    let over = if share >= 1.0 { 1.0 } else { 0.0 };
    (whole + over, share - over)
}

/// A texel coordinate brought into 0 to `size` - 1 by the address mode; none for the border's.
#[inline(always)]
fn wrapped(mode: u32, x: i32, size: i32) -> Option<u32> {
    if x >= 0 && x < size {
        return Some(x as u32);
    }
    let x = match mode {
        1 => if x < 0 { !x } else { x }.min(size - 1),   // MirrorClampToEdge
        2 => x.rem_euclid(size),                          // Repeat
        3 => match x.rem_euclid(2 * size) {               // MirrorRepeat
            x if x < size => x,
            x => 2 * size - 1 - x,
        },
        4 | 5 => return None,
        _ => if x < 0 { 0 } else { size - 1 },
    };
    Some(x as u32)
}

/// Which face a direction meets, and where: +X -X +Y -Y +Z -Z, as Metal and every GPU lay them out.
#[inline(always)]
fn face_of([x, y, z]: [f32; 3]) -> (u32, f32, f32) {
    let (ax, ay, az) = (x.abs(), y.abs(), z.abs());
    let (face, m, a, b) = if ax >= ay && ax >= az {
        if x < 0.0 { (1, ax, z, -y) } else { (0, ax, -z, -y) }
    } else if ay >= az {
        if y < 0.0 { (3, ay, x, -z) } else { (2, ay, x, z) }
    } else if z < 0.0 {
        (5, az, -x, -y)
    } else {
        (4, az, x, -y)
    };
    let o = if m > 0.0 { 0.5 / m } else { 0.0 };
    (face, fused(a, o, 0.5), fused(b, o, 0.5))
}

/// A texel past the edge of a cube's face is the one the next face has there: found by the way the eye looks at it. (Past
/// a corner no face has one: the nearest along the edge stands for it.)
fn over_the_edge(t: &Texture, size: i32, x: &mut i32, y: &mut i32, slice: &mut i32) {
    let (ox, oy) = (*x < 0 || *x >= size, *y < 0 || *y >= size);
    if !ox && !oy {
        return;
    }
    if ox && oy {
        *y = (*y).clamp(0, size - 1);
    }
    let n = size as f32;
    let place = |x: i32| fused(2.0, x as f32, 1.0) / n - 1.0;
    let (s, u) = (place(*x), place(*y));
    let face = *slice % 6;
    let (next, a, b) = face_of(match face {
        0 => [1.0, -u, -s],
        1 => [-1.0, -u, s],
        2 => [s, 1.0, u],
        3 => [s, -1.0, -u],
        4 => [s, -u, 1.0],
        _ => [-s, -u, -1.0],
    });
    *x = ((a * n) as i32).clamp(0, size - 1);
    *y = ((b * n) as i32).clamp(0, size - 1);
    *slice = (*slice + next as i32 - face).min(t.depth as i32 - 1);
}

/// The catmull-rom weights of Metal's bicubic filter (as the GPU's own cubic filter has them).
#[inline(always)]
fn cubic(f: f32) -> [f32; 4] {
    let f2 = f * f;
    let f3 = f2 * f;
    [
        fused(-0.5, f, fused(-0.5, f3, f2)),
        fused(1.5, f3, -(2.5 * f2)) + 1.0,
        fused(0.5, f, fused(-1.5, f3, 2.0 * f2)),
        fused(0.5, f3, -(0.5 * f2)),
    ]
}

/// A depth sampler's answer in the first channel: whether each reference passes against the texel there.
fn compare(s: &Sampler, reference: &Lanes, texels: &mut Texels) {
    for (t, r) in texels[0].iter_mut().zip(floats(reference)) {
        let (r, texel) = (held(r, 0.0, 1.0), f32::from_bits(*t));
        let passes = match s.compare {
            1 => r < texel,
            2 => r == texel,
            3 => r <= texel,
            4 => r > texel,
            5 => r != texel,
            6 => r >= texel,
            7 => true,
            _ => false,
        };
        *t = if passes { ONE } else { 0 };
    }
}

fn swizzled(t: &Texture, out: &mut Texels) {
    if t.swizzle == [2, 3, 4, 5] {
        return;
    }
    let was = *out;
    for (out, from) in out.iter_mut().zip(t.swizzle) {
        *out = match from {
            0 => [0; LANES],
            1 => [if t.integer { 1 } else { ONE }; LANES],
            n => was[usize::from(n - 2) % 4],
        };
    }
}

/// What is asked of a texture, beside where.
struct Asked<'a> {
    t: &'a Texture<'a>,
    s: Sampler,
    border: [u32; 4],
    cube: bool,
    offset: [Option<&'a Lanes>; 3],
    reference: Option<&'a Lanes>,
}

impl Asked<'_> {
    /// The texels at `x`, `y`, `z` of each lane's level, or the border.
    #[inline(always)]
    fn texels(&self, lv: &Row, [x, y, z]: [&Whole; 3], layer: &Whole, mask: u32, out: &mut Texels) {
        let (t, s) = (self.t, &self.s);
        let deep = t.kind == TYPE_3D;
        let mut at = Places::default();
        let mut border = 0;
        for i in each(mask) {
            let l = t.level(lv[i]);
            let u = wrapped(s.address[0], x[i], l.width as i32);
            let v = wrapped(s.address[1], y[i], l.height as i32);
            let slice = if deep { wrapped(s.address[2], z[i], t.depth as i32) } else { Some(layer[i] as u32) };
            match (u, v, slice) {
                (Some(u), Some(v), Some(slice)) => t.put(&mut at, i, lv[i], [u, v, slice, 0]),
                _ => border |= 1 << i,
            }
        }
        t.decode(&at, out);
        for i in each(border) {
            out.iter_mut().zip(self.border).for_each(|(out, border)| out[i] = border);
        }
        if let Some(reference) = self.reference {
            compare(s, reference, out);
        }
    }

    /// The lanes of `mask`, each at its level, filtered as `filter` says.
    fn level(&self, c: &Coordinates, lv: &Row, filter: u32, mask: u32, out: &mut Texels) {
        let t = self.t;
        let (deep, flat) = (t.kind == TYPE_3D, matches!(t.kind, TYPE_1D | TYPE_1D_ARRAY));
        let size = |n: u32| if self.s.normalized { n as f32 } else { 1.0 };
        let (mut u, mut v, mut w) = (c.s, c.t, c.r);
        for i in 0..LANES {
            // (a texture of more levels than one is never looked at by its texels' own numbers)
            let l = t.level(lv[i]);
            let [a, b, d] = if t.levels == 1 { [size(l.width), size(l.height), size(t.depth)] } else { [l.width as f32, l.height as f32, t.depth as f32] };
            (u[i], v[i], w[i]) = (u[i] * a, v[i] * b, w[i] * d);
        }
        let [ox, oy, oz] = self.offset.map(|o| o.map_or([0; LANES], |o| o.read().map(|o| o as i32)));
        let moved = |whole: &Floats, by: &Whole| made(|i| (whole[i] as i32).wrapping_add(by[i]));
        if filter == NEAREST {
            let whole = |v: &Floats| v.map(|v| floor(near(v)));
            let y = if flat { [0; LANES] } else { moved(&whole(&v), &oy) };
            return self.texels(lv, [&moved(&whole(&u), &ox), &y, &moved(&whole(&w), &oz)], &c.layer, mask, out);
        }
        let split = |v: &Floats, is: bool| {
            let (mut whole, mut share) = ([0.0; LANES], [0.0; LANES]);
            if is {
                for i in 0..LANES {
                    let v = near(v[i] - 0.5);
                    (whole[i], share[i]) = if filter == LINEAR { between(v) } else { (floor(v), v - floor(v)) };
                }
            }
            (whole, share)
        };
        let ((u, fx), (v, fy), (w, fz)) = (split(&u, true), split(&v, !flat), split(&w, deep));
        let x = moved(&u, &ox);
        let y = if flat { [0; LANES] } else { moved(&v, &oy) };
        let z = if deep { moved(&w, &oz) } else { [0; LANES] };
        let (taps, from) = if filter == CUBIC { (4, -1) } else { (2, 0) };
        // the share of tap `n` along one way, 1 along a way there is none
        let share = |f: &Floats, n: usize, is: bool| -> Floats {
            match (is, filter) {
                (false, _) => [1.0; LANES],
                (_, CUBIC) => made(|i| cubic(f[i])[n]),
                _ if n == 1 => *f,
                _ => f.map(|f| 1.0 - f),
            }
        };
        let mut texels = [[0; LANES]; 4];
        let mut started = false;
        for k in 0..if deep { taps } else { 1 } {
            let along_z = share(&fz, k, deep);
            for j in 0..if flat { 1 } else { taps } {
                let along_y = share(&fy, j, !flat);
                for h in 0..taps {
                    let along_x = share(&fx, h, true);
                    let step = |v: &Whole, n: usize, is: bool| if is { v.map(|v| v.wrapping_add(n as i32 + from)) } else { [0; LANES] };
                    let (mut xx, mut yy, zz, mut slices) = (step(&x, h, true), step(&y, j, !flat), step(&z, k, deep), c.layer);
                    if self.cube {
                        for i in each(mask) {
                            over_the_edge(t, t.level(lv[i]).width as i32, &mut xx[i], &mut yy[i], &mut slices[i]);
                        }
                    }
                    self.texels(lv, [&xx, &yy, &zz], &slices, mask, &mut texels);
                    let weight: Floats = made(|i| along_x[i] * along_y[i] * along_z[i]);
                    for (out, texels) in out.iter_mut().zip(&texels) {
                        for i in 0..LANES {
                            let (o, x) = (f32::from_bits(out[i]), f32::from_bits(texels[i]));
                            out[i] = if started { fused(x, weight[i], o) } else { x * weight[i] }.to_bits();
                        }
                    }
                    started = true;
                }
            }
        }
    }

    /// ...as the sampler says for a picture made larger or, in the lanes of `smaller`, smaller.
    fn filtered(&self, c: &Coordinates, lv: &Row, smaller: u32, mask: u32, out: &mut Texels) {
        let of = |filter| if self.t.integer { NEAREST } else { filter };
        let (min, mag) = (of(self.s.min), of(self.s.mag));
        let (less, more) = (mask & smaller, mask & !smaller);
        if min == mag || less == 0 || more == 0 {
            return self.level(c, lv, if less != 0 { min } else { mag }, mask, out);
        }
        let mut other = [[0; LANES]; 4];
        self.level(c, lv, mag, more, out);
        self.level(c, lv, min, less, &mut other);
        for (out, other) in out.iter_mut().zip(&other) {
            each(less).for_each(|i| out[i] = other[i]);
        }
    }
}

/// The level of detail of each lane from how the coordinates change a pixel across and a pixel down, in texels of level 0.
fn detail(t: &Texture, d: &[Floats; 6]) -> Floats {
    let l = t.level(0);
    let (w, h, z) = (l.width as f32, l.height as f32, t.depth as f32);
    let deep = t.kind == TYPE_3D;
    made(|i| {
        let far = |k: usize| {
            let (x, y, z) = (d[k][i] * w, d[k + 1][i] * h, if deep { d[k + 2][i] * z } else { 0.0 });
            fused(z, z, fused(x, x, y * y))
        };
        let r = most(far(0), far(3));
        if r > 0.0 { 0.5 * log2(r) } else { -127.0 }
    })
}

/// How a cube's places change on the face each lane looks at, `d` being how its direction does, as if the face went on past
/// its edges. (From the places themselves, a quad over an edge had its pixels a whole face apart, and read the smallest
/// level: a seam along every edge.)
fn slopes_on_face(at: &[Floats; 3], d: &mut [Floats; 6]) {
    for i in 0..LANES {
        let v = [at[0][i], at[1][i], at[2][i]];
        let [ax, ay, az] = v.map(f32::abs);
        let major = if ax >= ay && ax >= az { 0 } else if ay >= az { 1 } else { 2 };
        let (one, two) = (if major == 0 { 2 } else { 0 }, if major == 1 { 2 } else { 1 });
        let m = v[major].abs();
        let (sign, o) = (if v[major] < 0.0 { -1.0 } else { 1.0 }, if m > 0.0 { 0.5 / (m * m) } else { 0.0 });
        for k in [0, 3] {
            let (s, t, grows) = (d[k + one][i], d[k + two][i], sign * d[k + major][i]);
            d[k][i] = fused(s, m, -(v[one] * grows)) * o;
            d[k + 1][i] = fused(t, m, -(v[two] * grows)) * o;
            d[k + 2][i] = 0.0;
        }
    }
}
/// How a quad's places change across it and down it: `c`'s, or a cube's, which `at` has as directions.
fn differences(at: [Option<&Lanes>; 3], cube: bool, c: &Coordinates) -> [Floats; 6] {
    let across = |v: &Floats| made(|i| v[i | 1] - v[i & !1]);
    let down = |v: &Floats| made(|i| v[i | 2] - v[i & !2]);
    if !cube {
        return [across(&c.s), across(&c.t), across(&c.r), down(&c.s), down(&c.t), down(&c.r)];
    }
    let at = at.map(|v| v.map_or([0.0; LANES], floats));
    let mut d = [across(&at[0]), across(&at[1]), across(&at[2]), down(&at[0]), down(&at[1]), down(&at[2])];
    slopes_on_face(&at, &mut d);
    d
}

/// The slice of `depth` that a layer's number is.
#[inline(always)]
fn layer(l: f32, depth: u32) -> u32 {
    least(most(0.0, floor(l + 0.5)), (depth - 1) as f32) as u32
}
fn coordinates(t: &Texture, at: [Option<&Lanes>; 3], layer: Option<&Lanes>, dim: u32) -> Coordinates {
    let [s, tt, r] = at.map(|v| v.map_or([0.0; LANES], floats));
    let mut c = Coordinates { s, t: tt, r, layer: [0; LANES] };
    if dim == DIM_CUBE {
        let cubes = (t.depth / 6).max(1);
        let layer = layer.map_or([0.0; LANES], floats);
        for (i, layer) in layer.into_iter().enumerate() {
            let (face, a, b) = face_of([c.s[i], c.t[i], c.r[i]]);
            let cube = (most(0.0, floor(layer + 0.5)) as u32).min(cubes - 1);
            (c.s[i], c.t[i], c.r[i]) = (a, b, 0.0);
            c.layer[i] = (6 * cube + face).min(t.depth - 1) as i32;   // (a texture that is no cube, read as one, has fewer)
        }
    } else if let Some(layer) = layer {
        c.layer = floats(layer).map(|l| self::layer(l, t.depth) as i32);
    }
    c
}

/// Each lane's texel by its own whole coordinates; outside the texture zero, as `out` comes.
struct Fetch<'a> {
    at: [Option<Row>; 2],
    slice: Option<Row>,
    level: Option<&'a Lanes>,
    sample: Option<&'a Lanes>,
}
fn fetch(t: &Texture, f: &Fetch, mask: u32, out: &mut Texels) {
    static NOTHING: Row = [0; LANES];
    let [x, y, slice] = [&f.at[0], &f.at[1], &f.slice].map(|row| row.as_ref().unwrap_or(&NOTHING));
    let (level, sample) = (f.level.map(Lanes::read), f.sample.map(Lanes::read));
    let (level, sample) = (level.as_ref().unwrap_or(&NOTHING), sample.as_ref().unwrap_or(&NOTHING));
    let mut at = Places::default();
    for i in each(mask) {
        t.put(&mut at, i, level[i], [x[i], y[i], slice[i], sample[i]]);
    }
    if t.plain == Plain::Planes {
        let [luma, chroma] = t.planes();
        let (mut half, mut second) = (Places::default(), [[0; LANES]; 4]);
        for i in each(at.lanes()) {
            chroma.put(&mut half, i, 0, [x[i] / 2, y[i] / 2, 0, 0]);
        }
        luma.decode(&at, out);
        chroma.decode(&half, &mut second);
        (out[1], out[2]) = (second[0], second[1]);
    } else {
        t.decode(&at, out);
    }
    // (a format with fewer channels than four has the others in every lane)
    if at.lanes() != ALL {
        out.iter_mut().for_each(|out| *out = made(|i| if at.lanes() & 1 << i != 0 { out[i] } else { 0 }));
    }
    swizzled(t, out);
}

/// What most of a screen is made of: one level of an 8-bit texture or one of halves, nearest or linear, every texel inside it
/// (or held to its edge). The same arithmetic as [`Asked::level`]'s, with the four texels of a lane read as words and no
/// address worked out twice. False, and nothing done, for anything else.
fn plain(t: &Texture, s: &Sampler, [across, down]: [&Lanes; 2], layer: Option<&Lanes>, mask: u32, to: [Option<&Lanes>; 4]) -> bool {
    let (across, down) = (floats(across), floats(down));
    let layer = layer.map_or([0; LANES], |l| floats(l).map(|l| self::layer(l, t.depth)));
    let l = t.level(0);
    let (w, h) = if s.normalized { (l.width as f32, l.height as f32) } else { (1.0, 1.0) };
    let (right, bottom) = (l.width as i32 - 1, l.height as i32 - 1);
    let linear = s.min == LINEAR;
    let (mut fx, mut fy) = ([0.0; LANES], [0.0; LANES]);
    let (mut x0, mut y0) = ([0i32; LANES], [0i32; LANES]);
    if linear {
        for i in 0..LANES {
            let ((u, a), (v, b)) = (between(near(across[i] * w - 0.5)), between(near(down[i] * h - 0.5)));
            (x0[i], y0[i], fx[i], fy[i]) = (u as i32, v as i32, a, b);
        }
    } else {
        for i in 0..LANES {
            (x0[i], y0[i]) = (floor(near(across[i] * w)) as i32, floor(near(down[i] * h)) as i32);
        }
    }
    // each lane right on a texel: a layer drawn at its own size
    let whole = (0..LANES).fold(0, |some, i| some | fx[i].to_bits() | fy[i].to_bits()) == 0;
    // (a lane of no interest may stand anywhere: what it reads is held to the texture below. A texel whose share is nothing
    // counts as read all the same, for the border's sake)
    let next = i32::from(linear);
    let past = |x: &Whole, last: i32| {
        let outside = |i: usize| if mask & 1 << i != 0 { x[i] | last.wrapping_sub(x[i].wrapping_add(next)) } else { 0 };
        (0..LANES).fold(0, |past, i| past | outside(i)) < 0
    };
    if (s.address[0] != 0 && past(&x0, right)) || (s.address[1] != 0 && past(&y0, bottom)) {
        return false;
    }
    // (`Asked::level`'s weights, and its sum in its order)
    let mut weight = [[0.0; LANES]; 4];
    if !whole {
        for i in 0..LANES {
            let (a, b) = (1.0 - fx[i], 1.0 - fy[i]);
            (weight[0][i], weight[1][i], weight[2][i], weight[3][i]) = (a * b, fx[i] * b, a * fy[i], fx[i] * fy[i]);
        }
    }

    // each channel's own: one of a texel's four bytes or halves, or 4, a 0, or 5, a 1
    let own = match t.plain {
        Plain::Bgra => [2, 1, 0, 3],
        Plain::Red => [0, 4, 4, 5],       // (a channel alone is in the low byte)
        Plain::Alpha => [4, 4, 4, 0],
        _ => [0, 1, 2, 3],
    };
    let to = Channels { to, from: t.swizzle.map(|c| match c { 0 => 4, 1 => 5, c => own[usize::from(c - 2) % 4] }) };
    let mut at = Four::of(t);
    let four = matches!(t.plain, Plain::Rgba | Plain::Bgra);
    if let Some(rows) = if whole && four { block(t, &layer, &x0, &y0) } else { None } {
        let quad = |four: usize| {
            let (x, y) = (four % 4 * 2, four / 4 * 2);
            [rows[y][x], rows[y][x + 1], rows[y + 1][x], rows[y + 1][x + 1]]
        };
        to.give(&weight, |four| [quad(four)], of_bytes);
        return true;
    }
    if !at.at(&layer, &x0, &y0) {
        return false;
    }
    match (t.plain, whole) {
        // (what a blur is made of: CoreAnimation's are passes over RGBA16Float)
        (Plain::Halves, true) => to.give(&weight, |four| [at.read(0, four)], of_halves),
        (Plain::Halves, false) => to.give(&weight, |four| [0, 1, 2, 3].map(|n| at.read(n, four)), of_halves),
        (_, true) if four => to.give(&weight, |four| [at.read(0, four)], of_bytes),
        (_, false) if four && at.beside => to.give(&weight, |four| at.pairs(four), of_bytes),
        (_, false) if four => to.give(&weight, |four| [0, 1, 2, 3].map(|n| at.read(n, four)), of_bytes),
        (_, true) => to.give(&weight, |four| [at.read::<u8>(0, four).map(u32::from)], of_bytes),
        (_, false) => to.give(&weight, |four| [0, 1, 2, 3].map(|n| at.read::<u8>(n, four).map(u32::from)), of_bytes),
    }
    true
}
/// The slots the channels go to, and what goes to each: a texel's channel, or 4, a 0, or 5, a 1.
struct Channels<'a> {
    to: [Option<&'a Lanes>; 4],
    from: [usize; 4],
}
impl Channels<'_> {
    /// The one texel of each lane, or the sum of its four by their weights: `texels(four)` are those of the four lanes from
    /// 4 * `four` on, and `floats` makes channels of one of them.
    #[inline(always)]
    fn give<T, const N: usize>(&self, weight: &[Floats; 4], texels: impl Fn(usize) -> [[T; 4]; N], floats: impl Fn([T; 4]) -> [[f32; 4]; 4]) {
        let sum = |four: usize| {
            let mut sum = [[0.0; 4]; 4];
            for (n, texel) in texels(four).into_iter().enumerate() {
                let texel = floats(texel);
                let w: [f32; 4] = core::array::from_fn(|i| weight[n % 4][4 * four + i]);
                for (sum, texel) in sum.iter_mut().zip(texel) {
                    *sum = match (n, N) {
                        (_, 1) => texel,
                        (0, _) => core::array::from_fn(|i| texel[i] * w[i]),
                        _ => core::array::from_fn(|i| fused(texel[i], w[i], sum[i])),
                    };
                }
            }
            sum
        };
        // (the two orders a screen's textures have are not looked up)
        let (straight, turned) = (self.from == [0, 1, 2, 3], self.from == [2, 1, 0, 3]);
        for eight in 0..LANES / 8 {
            let (low, high) = (sum(2 * eight), sum(2 * eight + 1));
            let put = |to: &Option<&Lanes>, [a, b, c, d]: [f32; 4], [e, f, g, h]: [f32; 4]| {
                if let Some(to) = to {
                    to.put(eight, [a, b, c, d, e, f, g, h].map(f32::to_bits));
                }
            };
            if straight {
                self.to.iter().zip(low).zip(high).for_each(|((to, low), high)| put(to, low, high));
                continue;
            }
            if turned {
                put(&self.to[0], low[2], high[2]);
                put(&self.to[1], low[1], high[1]);
                put(&self.to[2], low[0], high[0]);
                put(&self.to[3], low[3], high[3]);
                continue;
            }
            for (to, from) in self.to.iter().zip(self.from) {
                let of = |sum: &[[f32; 4]; 4]| sum.get(from).copied().unwrap_or([if from == 5 { 1.0 } else { 0.0 }; 4]);
                put(to, of(&low), of(&high));
            }
        }
    }
}
/// The rows of texels the lanes are on where they are a block of eight by four of one slice, as a block of pixels is.
#[inline(always)]
fn block(t: &Texture, layer: &Row, x: &Whole, y: &Whole) -> Option<[[u32; 8]; 4]> {
    const X: Whole = [0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7];
    const Y: Whole = [0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3];
    let mut other = 0;
    for i in 0..LANES {
        other |= (x[i].wrapping_sub(x[0]) ^ X[i]) | (y[i].wrapping_sub(y[0]) ^ Y[i]) | (layer[i] ^ layer[0]) as i32;
    }
    if other != 0 {
        return None;
    }
    t.block(layer[0], u32::try_from(x[0]).ok()?, u32::try_from(y[0]).ok()?)
}

/// The operands of [`Op::Tex`] after its texture and sampler.
struct Call<'a> {
    flags: u32,
    at: [Option<&'a Lanes>; 3],
    layer: Option<&'a Lanes>,
    lod: Option<&'a Lanes>,
    reference: Option<&'a Lanes>,
    right: [Option<&'a Lanes>; 3],
    down: [Option<&'a Lanes>; 3],
    offset: [Option<&'a Lanes>; 3],
    sample: Option<&'a Lanes>,
}

fn sample(t: &Texture, given: &Sampler, call: &Call, mask: u32, out: &mut Texels) {
    let (op, dim) = (call.flags & 0xf, call.flags >> 4 & 7);
    let cube = dim == DIM_CUBE;
    if !t.is_there() {
        return;
    }
    if op == FETCH || op == FETCH_SAMPLE {
        let at = |k: usize| {
            let at = call.at[k]?.read();
            Some(call.offset[k].map_or(at, |by| made(|i| at[i].wrapping_add(by.lane(i).get()))))
        };
        let slice = if t.kind == TYPE_3D { at(2) } else { call.layer.map(Lanes::read) };
        let (level, sample) = if op == FETCH { (call.lod, None) } else { (None, call.sample) };
        return fetch(t, &Fetch { at: [at(0), at(1)], slice, level, sample }, mask, out);
    }
    if t.plain == Plain::Planes {
        return planes(t, given, call, mask, out);
    }
    let mut s = *given;
    if cube {
        (s.address[0], s.address[1]) = (0, 0);   // a face ends at its edge, whatever the address mode says
    }
    let reference = if call.flags & SHADOW != 0 { call.reference } else { None };
    let place = [call.at[0], call.at[1], if dim == DIM_3D || cube { call.at[2] } else { None }];
    let c = coordinates(t, place, call.layer, dim);
    asked(t, s, call, &c, reference, mask, out);
}
/// Each plane sampled as the texture it is, the second at half the size: the chroma reconstructed by the same filter.
#[inline(never)]
fn planes(t: &Texture, s: &Sampler, call: &Call, mask: u32, out: &mut Texels) {
    let [luma, chroma] = t.planes();
    let mut second = [[0; LANES]; 4];
    let half = Lanes::of(call.at[0].map_or([0.0; LANES], floats).map(|x| (x * 0.5).to_bits()));
    let down = Lanes::of(call.at[1].map_or([0.0; LANES], floats).map(|y| (y * 0.5).to_bits()));
    let at = if s.normalized { call.at } else { [Some(&half), Some(&down), call.at[2]] };
    sample(&luma, s, call, mask, out);
    sample(&chroma, s, &Call { at, ..*call }, mask, &mut second);
    (out[1], out[2], out[3]) = (second[0], second[1], [ONE; LANES]);
    swizzled(t, out);
}
/// [`sample`] where it takes the long way.
#[inline(never)]
fn asked(t: &Texture, s: Sampler, call: &Call, c: &Coordinates, reference: Option<&Lanes>, mask: u32, out: &mut Texels) {
    let (op, cube) = (call.flags & 0xf, call.flags >> 4 & 7 == DIM_CUBE);
    let one = if t.integer { 1 } else { ONE };
    let border = match s.border {
        1 | 2 if s.address.contains(&TO_BORDER) => [if s.border == 2 { one } else { 0 }; 3],
        _ => [0; 3],
    };
    // ("opaque zero without" alpha: MTLSampler.h)
    let opaque = if s.border != 0 && s.address.contains(&TO_BORDER) { true } else { !t.alpha };
    let border = [border[0], border[1], border[2], if opaque { one } else { 0 }];
    let f = Asked { t, s, border, cube, offset: call.offset, reference };

    if op == GATHER {
        // the four texels a linear filter would read, one component of each: (0, 1), (1, 1), (1, 0), (0, 0)
        let component = (call.flags >> 9 & 3) as usize;
        let l = t.level(0);
        let (w, h) = if s.normalized { (l.width as f32, l.height as f32) } else { (1.0, 1.0) };
        let whole = |v: &Floats, size: f32, by: i32, offset: Option<&Lanes>| -> Whole {
            made(|i| {
                let v = floor(least(most(v[i] * size - 0.5, -1.0e9), 1.0e9)) as i32;
                v.wrapping_add(by).wrapping_add(offset.map_or(0, |o| o.lane(i).get() as i32))
            })
        };
        for (out, [dx, dy]) in out.iter_mut().zip([[0, 1], [1, 1], [1, 0], [0, 0]]) {
            let (x, y) = (whole(&c.s, w, dx, call.offset[0]), whole(&c.t, h, dy, call.offset[1]));
            let mut texels = [[0; LANES]; 4];
            f.texels(&[0; LANES], [&x, &y, &c.layer], &c.layer, mask, &mut texels);
            if reference.is_none() {
                swizzled(t, &mut texels);
            }
            *out = texels[if reference.is_some() { 0 } else { component }];
        }
        return;
    }

    // Which levels, and whether the texture is being made larger or smaller: only where that can matter
    let mips = t.levels > 1 && s.mip != 0;
    let mut lod = [0.0; LANES];
    if mips || s.min != s.mag {
        if op == LEVEL {
            lod = call.lod.map_or(lod, floats);
        } else {
            let mut d = if op == GRADIENT {
                let row = |v: Option<&Lanes>| v.map_or([0.0; LANES], floats);
                let ([a, b, c], [d, e, f]) = (call.right.map(row), call.down.map(row));
                let mut d = [a, b, c, d, e, f];
                if cube {
                    slopes_on_face(&call.at.map(row), &mut d);
                }
                d
            } else {
                differences(call.at, cube, c)
            };
            if !s.normalized {
                for (d, size) in d.iter_mut().zip([t.width, t.height, t.depth, t.width, t.height, t.depth]) {
                    let o = 1.0 / size as f32;
                    d.iter_mut().for_each(|d| *d *= o);
                }
            }
            lod = detail(t, &d);
            if let Some(bias) = call.lod.filter(|_| op == BIAS) {
                lod.iter_mut().zip(floats(bias)).for_each(|(lod, bias)| *lod += bias);
            }
        }
        lod = lod.map(|l| held(l, s.lod_min, s.lod_max));
    }
    let smaller = (0..LANES).fold(0, |s, i| s | u32::from(lod[i] > 0.0) << i);
    let last = (t.levels - 1) as f32;
    if !mips {
        // one level: the first, or with no mip filter the one lod_min names
        let base = if t.levels > 1 && s.lod_min >= 1.0 { (s.lod_min as u32).min(t.levels - 1) } else { 0 };
        f.filtered(c, &[base; LANES], smaller, mask, out);
    } else if s.mip == 1 {
        let lv = lod.map(|l| least(most(ceil(l - 0.5), 0.0), last) as u32);
        f.filtered(c, &lv, smaller, mask, out);
    } else {
        let lod = lod.map(|l| least(most(l, 0.0), last));
        let lv = lod.map(|l| floor(l) as u32);
        let part: Floats = made(|i| lod[i] - floor(lod[i]));
        let between = mask & (0..LANES).fold(0, |b, i| b | u32::from(part[i] > 0.0) << i);
        f.filtered(c, &lv, smaller, mask, out);
        if between != 0 && !t.integer {
            let mut other = [[0; LANES]; 4];
            f.filtered(c, &lv.map(|l| (l + 1).min(t.levels - 1)), smaller, between, &mut other);
            for (out, other) in out.iter_mut().zip(&other) {
                for i in each(between) {
                    let (o, p) = (f32::from_bits(out[i]), f32::from_bits(other[i]));
                    out[i] = fused(p - o, part[i], o).to_bits();
                }
            }
        }
    }
    if call.flags & SHADOW != 0 {
        let answer = out[0];
        out[1..].fill(answer);
    } else {
        swizzled(t, out);
    }
}

/// The level each lane would read, held to those there are, and the same before.
fn level_asked(t: &Texture, s: &Sampler, at: [Option<&Lanes>; 3], dim: u32) -> [Row; 2] {
    if !t.is_there() || at[0].is_none() {
        return [[0; LANES]; 2];
    }
    let lod = detail(t, &differences(at, dim == DIM_CUBE, &coordinates(t, at, None, dim)));
    let last = least(s.lod_max, (t.levels - 1) as f32);
    let held = |l: f32| {
        let l = if l > s.lod_min { l } else { s.lod_min };
        let l = if l > 0.0 { l } else { 0.0 };
        if l < last { l } else { last }
    };
    [lod.map(|l| held(l).to_bits()), lod.map(f32::to_bits)]
}

/// The instruction `op`, one of a texture or an image, for the lanes of `mask`.
#[inline(never)]
pub(crate) fn instruction(b: &Batch, s: Slots, op: Op, args: &[u32], mask: u32) {
    let some = |n: u32| s.maybe(n);
    let give = |to: &[u32], out: &[Row]| {
        for (&d, out) in to.iter().zip(out).filter(|(d, _)| **d != NONE) {
            s.at(d).write(out);
        }
    };
    match op {
        Op::Tex => {
            let [d0, d1, d2, d3, t, sampler, flags, x, y, z, layer, lod, reference, rx, ry, rz, dx, dy, dz, ox, oy, oz, index] = first(args);
            let (view, how) = (b.view(t), b.sampler(sampler));
            let simple = flags & 0xf < FETCH && flags >> 4 & 7 == DIM_2D && flags & SHADOW == 0 && ox == NONE && oy == NONE;
            if simple && view.levels == 1 && how.min == how.mag && how.min < CUBIC && !matches!(view.plain, Plain::None | Plain::Planes) {
                if let (Some(across), Some(down)) = (some(x), some(y)) {
                    if plain(view, how, [across, down], some(layer), mask, [d0, d1, d2, d3].map(some)) {
                        return;
                    }
                }
            }
            let call = Call {
                flags,
                at: [x, y, z].map(some),
                layer: some(layer),
                lod: some(lod),
                reference: some(reference),
                right: [rx, ry, rz].map(some),
                down: [dx, dy, dz].map(some),
                offset: [ox, oy, oz].map(some),
                sample: some(index),
            };
            let mut out = [[0; LANES]; 4];
            sample(view, how, &call, mask, &mut out);
            give(&[d0, d1, d2, d3], &out);
        }
        Op::TexSize => {
            let [d0, d1, d2, t, lod] = first(args);
            let (t, lod) = (b.view(t), some(lod).map_or([0; LANES], Lanes::read));
            for (k, d) in [d0, d1, d2].into_iter().enumerate().filter(|(_, d)| *d != NONE) {
                let size = |l: u32| {
                    let l = l.min(t.levels - 1);
                    let depth = match t.kind {
                        TYPE_3D => (t.depth >> l).max(1),
                        TYPE_CUBE_ARRAY => t.depth / 6,
                        _ => t.depth,
                    };
                    // a 1D array is (width, layers)
                    let size = [t.level(l).width, if t.kind == TYPE_1D_ARRAY { depth } else { t.level(l).height }, depth];
                    if t.is_there() { size[k] } else { 0 }
                };
                s.at(d).write(&lod.map(size));
            }
        }
        Op::TexLevels => {
            let [d, t] = first(args);
            let t = b.view(t);
            s.at(d).fill(if t.is_there() { t.levels } else { 0 });
        }
        Op::TexSamples => {
            let [d, t] = first(args);
            s.at(d).fill(b.view(t).samples);
        }
        Op::TexLod => {
            let [held, raw, t, sampler, flags, x, y, z] = first(args);
            give(&[held, raw], &level_asked(b.view(t), b.sampler(sampler), [x, y, z].map(some), flags >> 4 & 7));
        }
        Op::ImageLoad => {
            let [d0, d1, d2, d3, t, x, y, z, index] = first(args);
            let t = b.view(t);
            let row = |n: u32| some(n).map(Lanes::read);
            let (at, slice) = match t.kind {
                TYPE_1D => ([row(x), None], if t.depth > 1 { row(z) } else { None }),
                TYPE_1D_ARRAY => ([row(x), None], row(y)),
                TYPE_3D | TYPE_2D_ARRAY => ([row(x), row(y)], row(z)),
                _ => ([row(x), row(y)], if t.depth > 1 { row(z) } else { None }),
            };
            let mut out = [[0; LANES]; 4];
            if t.is_there() {
                fetch(t, &Fetch { at, slice, level: None, sample: some(index) }, mask, &mut out);
            }
            give(&[d0, d1, d2, d3], &out);
        }
        Op::ImageStore => {
            let [t, x, y, z, r, g, bl, a] = first(args);
            let t = b.view(t);
            let row = |n: u32| some(n).map_or([0; LANES], Lanes::read);
            let (x, y, z, none) = (row(x), row(y), row(z), [0; LANES]);
            let (y, slice) = match t.kind {
                TYPE_1D => (&none, &none),
                TYPE_1D_ARRAY => (&none, &y),
                TYPE_3D | TYPE_2D_ARRAY => (&y, &z),
                _ => (&y, if t.depth == 1 { &none } else { &z }),
            };
            let mut at = Places::default();
            for i in each(mask & b.covered) {
                t.put(&mut at, i, 0, [x[i], y[i], slice[i], 0]);
            }
            t.encode(&at, &[r, g, bl, a].map(row));
        }
        _ => {
            let [d0, d1, d2, t] = first(args);
            let t = b.view(t);
            let depth = if t.kind == TYPE_CUBE_ARRAY { t.depth / 6 } else { t.depth };
            let size = [t.width, if t.kind == TYPE_1D_ARRAY { depth } else { t.height }, depth];
            for (d, size) in [d0, d1, d2].into_iter().zip(size).filter(|(d, _)| *d != NONE) {
                s.at(d).fill(if t.is_there() { size } else { 0 });
            }
        }
    }
}

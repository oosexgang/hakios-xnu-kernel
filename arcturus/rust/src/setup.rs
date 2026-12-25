//! A draw's primitives made into triangles for the tiles: cut where they leave what can be seen, put into the window, their
//! edges and planes worked out. `cpu/setup.cpp` has the C++, and the two agree to the bit: neither multiplies and adds in
//! one step.

/// The steps of a pixel a position is snapped to.
const SUB: f32 = 256.0;
/// A triangle reaching further than this from the window is clipped to it.
const GUARD: f32 = 16384.0;
/// Of what clipping leaves of a triangle: a corner more a plane, of 15.
pub const MOST_CORNERS: usize = 3 + 16;
/// The triangles a primitive becomes: each edge of such a polygon a line, each line two.
pub const MOST_TRIS: usize = 2 * MOST_CORNERS;

/// Bits of [`Draw::is`].
pub mod draws {
    #![allow(missing_docs)] // (the header has them)
    pub const DEPTH_CLAMP: u32 = 1;
    pub const OUTLINED: u32 = 2;
    pub const COUNTER_CLOCKWISE: u32 = 4;
}

/// Bits for the planes a vertex lies outside of: the window's sides, the depths, the eye, the guard band, then the clip
/// distances.
const SIDES: u32 = 15;
const NEAR: u32 = 16;
const FAR: u32 = 32;
const BEHIND: u32 = 64;
const BAND: u32 = 128;
const CLIPS: u32 = 256;

/// A place in the window: x, y, depth, 1 / w. Before [`Draw::window`], one in clip space.
type Place = [f32; 4];

/// A triangle, or a point's square, ready for the tiles (setup.hpp: `Tri`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Tri {
    /// the edges: a * x + b * y + c in the steps of a pixel, 0 or more inside
    pub c: [i64; 3],
    /// what an edge gains a step right
    pub a: [i32; 3],
    /// and a step down
    pub b: [i32; 3],
    /// the pixels it may reach: x, y, x, y, past the last
    pub reach: [i32; 4],
    /// the first vertex in the window
    pub origin: [f32; 2],
    /// what the second vertex's share gains a pixel right and down
    pub share1: [f32; 2],
    /// and the third's
    pub share2: [f32; 2],
    /// each vertex's depth
    pub z: [f32; 3],
    /// and 1 / w
    pub w: [f32; 3],
    /// and its varyings
    pub at: [*const f32; 3],
    /// those of the vertex that provokes
    pub flat: *const f32,
    /// a point's side; 0 for a triangle
    pub square: f32,
    /// its number in the instance
    pub primitive: u32,
    /// it faces the eye
    pub front: u32,
    /// every 1 / w is the same
    pub level: u32,
}

/// What the encoder had set, and where the arrays of [`Vertices`] lie (setup.hpp: `Draw`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Draw {
    /// 4 floats a vertex
    pub position: *const f32,
    /// `stride` floats a vertex
    pub varyings: *const f32,
    /// 8 a vertex, or null
    pub distances: *const f32,
    /// 1 a vertex, or null
    pub sizes: *const f32,
    /// how many vertices
    pub vertices: u64,
    /// `sides` a primitive
    pub primitives: *const u32,
    /// the vertices of a primitive
    pub sides: u32,
    /// the primitives of an instance
    pub each: u32,
    /// and its vertices
    pub per_instance: u32,
    /// the varyings of a vertex
    pub stride: u32,
    /// the clip distances in use, a bit each
    pub clips: u32,
    /// [`draws`]
    pub is: u32,
    /// MTLCullMode
    pub cull: u32,
    /// the viewport's, in pixels
    pub centre: [f32; 2],
    /// and half its sides
    pub half: [f32; 2],
    /// the depth nearest the eye
    pub near: f32,
    /// and how far it is from there to the farthest
    pub range: f32,
    /// how far out of the viewport a triangle may reach, in halves of it
    pub guard: [f32; 2],
    /// the scissor and the viewport, inside the window: x, y, x, y, past the last
    pub seen: [i32; 4],
    /// constant, slope, clamp
    pub bias: [f32; 3],
    /// (nothing)
    pub pad: u32,
}

/// What the vertex stage wrote, and which of it makes a primitive.
#[derive(Clone, Copy, Debug)]
pub struct Vertices<'a> {
    /// where each is in clip space
    pub position: &'a [[f32; 4]],
    /// `stride` floats a vertex
    pub varyings: &'a [f32],
    /// each one's clip distances, where any is in use
    pub distances: &'a [[f32; 8]],
    /// 1 a vertex, or none
    pub sizes: &'a [f32],
    /// `sides` a primitive
    pub primitives: &'a [u32],
}

/// Where the triangles go, and the varyings of the vertices clipping makes.
#[derive(Debug)]
pub struct Room<'a> {
    /// the triangles
    pub tris: &'a mut [Tri],
    /// how many there are
    pub count: usize,
    /// the varyings
    pub made: &'a mut [f32],
    /// how many there are
    pub made_count: usize,
}

/// A vertex of a primitive as the vertex stage left it.
#[derive(Clone, Copy)]
struct Vertex<'a> {
    p: &'a Place,
    distances: Option<&'a [f32; 8]>,
    at: &'a [f32],
    size: f32,
}

// (C++'s min and max, which say what they answer where one is no number)
fn least(a: f32, b: f32) -> f32 {
    if b < a { b } else { a }
}
fn most(a: f32, b: f32) -> f32 {
    if a < b { b } else { a }
}

/// `v` to the nearest whole number, an even one of two as near; `v` below 2^31.
fn nearest(v: f32) -> i32 {
    // (so large that a step of it is 1: the sum is rounded to a whole number, and holds it in its lowest bits)
    const LARGE: f64 = 6755399441055744.0;
    (f64::from(v) + LARGE).to_bits().wrapping_sub(LARGE.to_bits()) as i32
}
/// (32 bits by 32 always go into 64)
fn times(a: i32, b: i32) -> i64 {
    i64::from(a) * i64::from(b)
}
fn floor(v: f32) -> i32 {
    let down = v as i32;
    down - i32::from(down as f32 > v)
}
fn ceil(v: f32) -> i32 {
    let down = v as i32;
    down + i32::from((down as f32) < v)
}

/// The last of the 23 bits of a float as large as `most`, 0 or more.
fn last_bit(most: f32) -> f32 {
    if most == f32::INFINITY {
        return most;
    }
    let exponent = if most > 0.0 { (most.to_bits() >> 23).max(1) } else { 1 };
    // (2^(exponent - 127 - 23), which is a subnormal for the smallest)
    f32::from_bits(if exponent > 23 { (exponent - 23) << 23 } else { 1 << (exponent - 1) })
}

impl Draw {
    fn has(&self, bit: u32) -> bool {
        self.is & bit != 0
    }

    fn window(&self, p: &Place) -> Place {
        let r = 1.0 / p[3];
        [self.centre[0] + p[0] * r * self.half[0], self.centre[1] - p[1] * r * self.half[1], self.near + p[2] * r * self.range, r]
    }

    /// The planes `v` lies outside of. Each is asked as "is it inside", so that what is no number is outside.
    #[inline(always)]
    fn outside(&self, v: &Vertex) -> u32 {
        let [x, y, z, w] = *v.p;
        let plane = |inside: bool, bit: u32| if inside { 0 } else { bit };
        let sides = plane(x >= -w, 1) | plane(x <= w, 2) | plane(y >= -w, 4) | plane(y <= w, 8);
        let depths = if self.has(draws::DEPTH_CLAMP) { 0 } else { plane(z >= 0.0, NEAR) | plane(z <= w, FAR) };
        let band = plane(x.abs() <= w * self.guard[0], BAND) | plane(y.abs() <= w * self.guard[1], BAND);
        let clips = v.distances.map_or(0, |d| {
            let used = |c: usize| self.clips >> c & 1 != 0;
            d.iter().enumerate().fold(0, |o, (c, d)| o | if *d >= 0.0 || !used(c) { 0 } else { CLIPS << c })
        });
        sides | depths | plane(w > 0.0, BEHIND) | band | clips
    }

    /// `N` corners' values at each plane a primitive is cut at, 0 or more inside.
    fn planes<const N: usize>(&self, v: &[Vertex; N], mut cut: impl FnMut([f32; N])) {
        cut(v.map(|v| v.p[3] - 1e-6));
        if !self.has(draws::DEPTH_CLAMP) {
            cut(v.map(|v| v.p[2]));
            cut(v.map(|v| v.p[3] - v.p[2]));
        }
        for c in 0..2 {
            cut(v.map(|v| v.p[3] * self.guard[c] - v.p[c]));
            cut(v.map(|v| v.p[3] * self.guard[c] + v.p[c]));
        }
        for c in (0..8).filter(|c| self.clips >> c & 1 != 0) {
            cut(v.map(|v| v.distances.map_or(0.0, |d| d[c])));
        }
    }

    fn culled(&self, front: bool) -> bool {
        (self.cull == 1 && front) || (self.cull == 2 && !front)
    }
    fn faces(&self, clockwise: bool) -> bool {
        clockwise != self.has(draws::COUNTER_CLOCKWISE)
    }

    fn biased(&self) -> bool {
        self.bias[0] != 0.0 || self.bias[1] != 0.0
    }
    /// What the depth bias comes to over a triangle of depths `z` (render.hpp: `DepthBias`).
    fn bias_of(&self, z: &[f32; 3], share1: &[f32; 2], share2: &[f32; 2]) -> f32 {
        let [constant, slope, clamp] = self.bias;
        let (d1, d2) = (z[1] - z[0], z[2] - z[0]);
        let along = |c: usize| (d1 * share1[c] + d2 * share2[c]).abs();
        let steep = most(along(0), along(1));
        let by = constant * last_bit(most(most(z[0].abs(), z[1].abs()), z[2].abs())) + slope * steep;
        if clamp > 0.0 {
            least(by, clamp)
        } else if clamp < 0.0 {
            most(by, clamp)
        } else {
            by
        }
    }
}

/// How a triangle faces: its own way, or as the line does that it is half of.
#[derive(Clone, Copy, PartialEq)]
enum Facing {
    Own,
    Line(bool),
}

struct Setup<'a, 'r> {
    d: &'a Draw,
    from: Vertices<'a>,
    out: &'a mut Room<'r>,
    /// the primitive, and the varyings of the vertex that provokes
    number: u32,
    flat: *const f32,
}

impl<'a> Setup<'a, '_> {
    #[inline(always)]
    fn vertex(&self, v: usize) -> Vertex<'a> {
        let (from, stride) = (&self.from, self.d.stride as usize);
        Vertex {
            p: &from.position[v],
            distances: if self.d.clips != 0 { Some(&from.distances[v]) } else { None },
            at: &from.varyings[v * stride..][..stride],
            size: if from.sizes.is_empty() { 1.0 } else { from.sizes[v] },
        }
    }

    /// The varyings of a vertex that clipping makes.
    fn corner(&mut self, of: impl Fn(usize) -> f32) -> *const f32 {
        let made = &mut self.out.made[self.out.made_count..][..self.d.stride as usize];
        self.out.made_count += made.len();
        for (c, m) in made.iter_mut().enumerate() {
            *m = of(c);
        }
        made.as_ptr()
    }

    /// False: there is no room for the varyings of what clipping makes of it, and it is not done.
    fn primitive<const N: usize>(&mut self, corners: &[u32; N], base: usize) -> bool {
        let d = self.d;
        let v = corners.map(|k| self.vertex(base + k as usize));
        let (mut all, mut any) = (!0, 0);
        for v in &v {
            let o = d.outside(v);
            all &= o;
            any |= o;
        }
        self.flat = v[0].at.as_ptr();
        if N == 1 {
            // a point is there while its centre is in front of the eye and between the depths, however far it reaches
            if any & !(SIDES | BAND) == 0 {
                self.point(&v[0]);
            }
            return true;
        }
        if all & !BAND != 0 {
            return true;
        }
        let cut = any & !SIDES != 0;
        if cut && self.out.made.len() - self.out.made_count < MOST_CORNERS * d.stride as usize {
            return false;
        }
        if let [a, b] = v[..] {
            self.cut_line(&[a, b], cut);
        } else if let [a, b, c] = v[..] {
            if cut {
                self.clipped(&[a, b, c]);
                return true;
            }
            let (w, at) = ([d.window(a.p), d.window(b.p), d.window(c.p)], [a.at.as_ptr(), b.at.as_ptr(), c.at.as_ptr()]);
            if d.has(draws::OUTLINED) {
                self.outline(&w, &at);
            } else {
                self.triangle(&w, at, Facing::Own);
            }
        }
        true
    }

    /// A line, cut where it leaves what can be seen: its two ends' shares, then a thin rectangle.
    fn cut_line(&mut self, v: &[Vertex; 2], cut: bool) {
        let d = self.d;
        let (mut from, mut to, mut seen) = (0.0, 1.0, true);
        if cut {
            d.planes(v, |[a, b]| match (a >= 0.0, b >= 0.0) {
                (true, true) => {}
                (false, false) => seen = false,
                _ if a < 0.0 => from = most(from, a / (a - b)),
                _ => to = least(to, a / (a - b)),
            });
            let left = seen && from < to;
            if !left {
                return;
            }
        }
        if from == 0.0 && to == 1.0 {
            return self.line(&d.window(v[0].p), &d.window(v[1].p), [v[0].at.as_ptr(), v[1].at.as_ptr()], true);
        }
        let ends = [from, to].map(|s| {
            let mix = |a: f32, b: f32| a + (b - a) * s;
            (d.window(&[0, 1, 2, 3].map(|c| mix(v[0].p[c], v[1].p[c]))), self.corner(|c| mix(v[0].at[c], v[1].at[c])))
        });
        self.line(&ends[0].0, &ends[1].0, [ends[0].1, ends[1].1], true);
    }

    /// A triangle that leaves the depth range, the guard band or a clip distance: cut plane by plane, and the polygon that is
    /// left as a fan. A vertex made on the way is a mix of the three, kept as how much of each.
    fn clipped(&mut self, v: &[Vertex; 3]) {
        let d = self.d;
        let mut poly = [[0f32; 3]; MOST_CORNERS];
        (poly[0][0], poly[1][1], poly[2][2]) = (1.0, 1.0, 1.0);
        let mut count = 3;
        d.planes(v, |value| {
            if count == 0 || value.iter().all(|v| *v >= 0.0) {
                return;
            }
            let was = poly;
            let mut made = 0;
            // (a plane leaves a polygon once and comes back once. Along an edge that lies in the plane rounding may have it do
            // so oftener, and what there is no room for is then narrower than a step of a pixel)
            let mut keep = |c: [f32; 3]| {
                if let Some(to) = poly.get_mut(made) {
                    *to = c;
                    made += 1;
                }
            };
            let of = |c: &[f32; 3]| c[0] * value[0] + c[1] * value[1] + c[2] * value[2];
            for i in 0..count {
                let (a, b) = (&was[i], &was[if i + 1 == count { 0 } else { i + 1 }]);
                let (va, vb) = (of(a), of(b));
                let (ina, inb) = (va >= 0.0, vb >= 0.0);
                if ina {
                    keep(*a);
                }
                if ina != inb {
                    // (from the inside end always, so that the neighbour across the edge makes the same vertex)
                    let (s, e, vs, ve) = if ina { (a, b, va, vb) } else { (b, a, vb, va) };
                    let u = vs / (vs - ve);
                    keep([0, 1, 2].map(|k| s[k] + (e[k] - s[k]) * u));
                }
            }
            count = made;
        });
        if count < 3 {
            return;
        }
        let mut w = [[0f32; 4]; MOST_CORNERS];
        let mut at = [core::ptr::null(); MOST_CORNERS];
        for ((s, w), at) in poly[..count].iter().zip(&mut w).zip(&mut at) {
            let mix = |a: f32, b: f32, c: f32| a * s[0] + b * s[1] + c * s[2];
            *w = d.window(&[0, 1, 2, 3].map(|c| mix(v[0].p[c], v[1].p[c], v[2].p[c])));
            *at = match (0..3).rev().find(|&k| s[k] == 1.0) {
                Some(k) => v[k].at.as_ptr(),
                None => self.corner(|c| mix(v[0].at[c], v[1].at[c], v[2].at[c])),
            };
        }
        if d.has(draws::OUTLINED) {
            return self.outline(&w[..count], &at[..count]);
        }
        for i in 1..count - 1 {
            self.triangle(&[w[0], w[i], w[i + 1]], [at[0], at[i], at[i + 1]], Facing::Own);
        }
    }

    /// The edges of a polygon, a triangle or what clipping left of one, each a line; the polygon's facing and its depth bias
    /// are theirs.
    fn outline(&mut self, w: &[Place], at: &[*const f32]) {
        let d = self.d;
        let (mut area, mut best) = (0f64, 0f64);
        let (mut z, mut share1, mut share2) = ([0f32; 3], [0f32; 2], [0f32; 2]);
        for i in 1..w.len() - 1 {
            let off = |k: usize, c: usize| f64::from(w[k][c] - w[0][c]);
            let (x1, y1, x2, y2) = (off(i, 0), off(i, 1), off(i + 1, 0), off(i + 1, 1));
            let twice = x1 * y2 - y1 * x2;
            area += twice;
            if twice.abs() > best.abs() {
                // (the plane of the depths, from the widest of its triangles)
                best = twice;
                share1 = [(y2 / twice) as f32, (-x2 / twice) as f32];
                share2 = [(-y1 / twice) as f32, (x1 / twice) as f32];
                z = [w[0][2], w[i][2], w[i + 1][2]];
            }
        }
        if area == 0.0 || best == 0.0 {
            return;
        }
        let front = d.faces(area > 0.0);
        if d.culled(front) {
            return;
        }
        let by = if d.biased() { d.bias_of(&z, &share1, &share2) } else { 0.0 };
        let raised = |k: usize| [w[k][0], w[k][1], w[k][2] + by, w[k][3]];
        for i in 0..w.len() {
            let j = if i + 1 == w.len() { 0 } else { i + 1 };
            self.line(&raised(i), &raised(j), [at[i], at[j]], front);
        }
    }

    fn triangle(&mut self, w: &[Place; 3], at: [*const f32; 3], facing: Facing) {
        let d = self.d;
        const FARTHEST: f32 = 2.0 * GUARD + 65536.0;
        if !w.iter().all(|w| w[0].abs() <= FARTHEST && w[1].abs() <= FARTHEST) {
            return;
        }
        let (x, y) = (w.map(|w| nearest(w[0] * SUB)), w.map(|w| nearest(w[1] * SUB)));
        // (y runs down: a positive area is clockwise as the eye sees it)
        let (x1, y1, x2, y2) = (x[1] - x[0], y[1] - y[0], x[2] - x[0], y[2] - y[0]);
        let area = times(x1, y2) - times(y1, x2);
        if area == 0 {
            return;
        }
        let front = match facing {
            Facing::Own => d.faces(area > 0),
            Facing::Line(front) => front,
        };
        if facing == Facing::Own && d.culled(front) {
            return;
        }
        // the pixels whose centres the bounds can hold (a sample may lie half a pixel off its centre)
        let low = |v: &[i32; 3]| v[0].min(v[1]).min(v[2]) >> 8;
        let high = |v: &[i32; 3]| (v[0].max(v[1]).max(v[2]) >> 8) + 1;
        let reach = [d.seen[0].max(low(&x)), d.seen[1].max(low(&y)), d.seen[2].min(high(&x)), d.seen[3].min(high(&y))];
        if reach[0] >= reach[2] || reach[1] >= reach[3] {
            return;
        }
        let edge = |i: usize, j: usize| {
            let (dx, dy) = (x[j] - x[i], y[j] - y[i]);
            // a left or a top edge: what lies on it is this triangle's
            let mine = dy < 0 || (dy == 0 && dx > 0);
            (-dy, dx, times(dy, x[i]) - times(dx, y[i]) - i64::from(!mine))
        };
        let [e0, e1, e2] = if area > 0 { [edge(0, 1), edge(1, 2), edge(2, 0)] } else { [edge(0, 2), edge(2, 1), edge(1, 0)] };
        let r = f64::from(SUB) / area as f64;
        let share1 = [(f64::from(y2) * r) as f32, (-f64::from(x2) * r) as f32];
        let share2 = [(-f64::from(y1) * r) as f32, (f64::from(x1) * r) as f32];
        let mut z = w.map(|w| w[2]);
        if facing == Facing::Own && d.biased() {
            let by = d.bias_of(&z, &share1, &share2);
            z = z.map(|z| z + by);
        }
        let inverse = w.map(|w| w[3]);
        self.add(Tri {
            c: [e0.2, e1.2, e2.2],
            a: [e0.0, e1.0, e2.0],
            b: [e0.1, e1.1, e2.1],
            reach,
            origin: [x[0] as f32 / SUB, y[0] as f32 / SUB],
            share1,
            share2,
            z,
            w: inverse,
            at,
            flat: self.flat,
            square: 0.0,
            primitive: self.number,
            front: front.into(),
            level: (inverse[0] == inverse[1] && inverse[0] == inverse[2]).into(),
        });
    }

    /// One pixel wide, measured across the axis it runs along the least: a pixel a column (or a row).
    fn line(&mut self, a: &Place, b: &Place, at: [*const f32; 2], front: bool) {
        let flatter = (b[0] - a[0]).abs() >= (b[1] - a[1]).abs();
        let (ox, oy) = if flatter { (0.0, 0.5) } else { (0.5, 0.0) };
        let less = |p: &Place| [p[0] - ox, p[1] - oy, p[2], p[3]];
        let more = |p: &Place| [p[0] + ox, p[1] + oy, p[2], p[3]];
        self.triangle(&[less(a), less(b), more(b)], [at[0], at[1], at[1]], Facing::Line(front));
        self.triangle(&[less(a), more(b), more(a)], [at[0], at[1], at[0]], Facing::Line(front));
    }

    fn point(&mut self, v: &Vertex) {
        let d = self.d;
        let w = d.window(v.p);
        // (Metal's largest point; what is no number is the least)
        let size = if v.size >= 1.0 { least(v.size, 511.0) } else { 1.0 };
        if !(w[0].abs() <= GUARD && w[1].abs() <= GUARD) {
            return;
        }
        let origin = [w[0] - size / 2.0, w[1] - size / 2.0];
        let reach = [
            d.seen[0].max(floor(origin[0])),
            d.seen[1].max(floor(origin[1])),
            d.seen[2].min(ceil(origin[0] + size)),
            d.seen[3].min(ceil(origin[1] + size)),
        ];
        if reach[0] >= reach[2] || reach[1] >= reach[3] {
            return;
        }
        self.add(Tri {
            c: [0; 3],
            a: [0; 3],
            b: [0; 3],
            reach,
            origin,
            share1: [0.0; 2],
            share2: [0.0; 2],
            z: [w[2]; 3],
            w: [w[3]; 3],
            at: [self.flat; 3],
            flat: self.flat,
            square: size,
            primitive: self.number,
            front: 1,
            level: 1,
        });
    }

    fn add(&mut self, t: Tri) {
        self.out.tris[self.out.count] = t;
        self.out.count += 1;
    }
}

/// The primitives `from` to `to` of `draw` (an instance's after another's) added to `out`, as far as there is room for all one
/// may become: the first not done, `to` after the last. [`MOST_TRIS`] triangles are enough to go on, and [`MOST_CORNERS`]
/// times the stride of floats where a primitive has to be cut.
pub fn run(draw: &Draw, vertices: Vertices, from: u32, to: u32, out: &mut Room) -> u32 {
    match draw.sides {
        1 => run_of::<1>(draw, vertices, from, to, out),
        2 => run_of::<2>(draw, vertices, from, to, out),
        _ => run_of::<3>(draw, vertices, from, to, out),
    }
}

/// [`run`] for primitives of `N` corners.
fn run_of<const N: usize>(draw: &Draw, vertices: Vertices, from: u32, to: u32, out: &mut Room) -> u32 {
    let (corners, _) = vertices.primitives.as_chunks::<N>();
    let mut s = Setup { d: draw, from: vertices, out, number: 0, flat: core::ptr::null() };
    for at in from..to {
        if s.out.tris.len() - s.out.count < MOST_TRIS {
            return at;
        }
        s.number = at % draw.each;
        let base = (at / draw.each) as usize * draw.per_instance as usize;
        if !s.primitive(&corners[s.number as usize], base) {
            return at;
        }
    }
    to
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn whole_numbers_are_the_nearest() {
        for (v, near, down, up) in [(2.5, 2, 2, 3), (3.5, 4, 3, 4), (-2.5, -2, -3, -2), (-3.5, -4, -4, -3), (-0.25, 0, -1, 0), (7.0, 7, 7, 7), (0.75, 1, 0, 1)] {
            assert_eq!((nearest(v), floor(v), ceil(v)), (near, down, up), "{v}");
        }
    }

    #[test]
    fn the_last_bit_is_a_step() {
        for v in [1.0f32, 0.5, 0.75, 1e-30, 1e-38, 3e-39, 1e-45, 1e30] {
            assert_eq!(last_bit(v), f32::from_bits(v.to_bits() + 1) - v, "{v}");
        }
        assert_eq!((last_bit(0.0), last_bit(f32::INFINITY)), (f32::from_bits(1), f32::INFINITY));
    }
}

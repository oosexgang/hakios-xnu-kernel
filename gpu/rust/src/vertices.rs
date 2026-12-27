//! A draw's vertex stage, a run of its vertices at a time: which each lane is, its attributes, the stage, and what it leaves put
//! where the setup reads it. `cpu/vertices.cpp` has the C++, and the two leave the same bytes.

use crate::assemble;
use crate::attributes;
use crate::exec::LANES;
use crate::ffi::{Kept, VertexStage, Vertices};
use crate::program::{out, system};

/// The vertices from `first`, a multiple of 32, up to `last` of all the instances'. `fresh`: `stage` has not run for this draw.
pub(crate) fn shade(d: &Vertices, first: u64, last: u64, stage: &mut VertexStage, kept: &mut Kept, fresh: bool) {
    let each = u64::from(d.per_instance).max(1);
    if fresh {
        let s = stage.begin();
        s[system::BASE_VERTEX] = [d.base_vertex; LANES];
        s[system::FIRST_VERTEX] = [d.base_vertex; LANES];
        s[system::BASE_INSTANCE] = [d.base_instance; LANES];
        stage.preamble();
    }
    // (the vertex of its instance that comes next, and which that is)
    let (mut v, mut turn) = ((first % each) as u32, (first / each) as u32);
    let mut from = first;
    while from < last {
        let count = (last - from).min(LANES as u64) as usize;
        let (mut vertex, mut instance) = ([0; LANES], [0; LANES]);
        let mut done = 0;
        while done < count {
            let run = (count - done).min((d.per_instance - v) as usize);
            let lanes = &mut vertex[done..done + run];
            match d.named() {
                [] => lanes.iter_mut().zip(d.first_vertex.wrapping_add(v)..).for_each(|(to, v)| *to = v),
                named => lanes.iter_mut().zip(&named[v as usize..]).for_each(|(to, v)| *to = v.wrapping_add(d.base_vertex)),
            }
            instance[done..done + run].fill(turn);
            done += run;
            v += run as u32;
            if v == d.per_instance {
                (v, turn) = (0, turn.wrapping_add(1));
            }
        }
        let rows = stage.rows();
        for f in d.fetches.get() {
            let to = &mut rows.given.as_chunks_mut::<4>().0[f.location()];
            if let Some(rate) = f.rate() {
                let step = instance.map(|i| d.base_instance.wrapping_add(i.checked_div(rate).unwrap_or(0)));
                attributes::fetch(f, &step, count as u32, to);
            } else {
                attributes::fetch(f, &vertex, count as u32, to);
            }
        }
        rows.systems[system::VERTEX] = vertex;
        rows.systems[system::INSTANCE] = instance;
        stage.run(count);
        let left = &stage.rows().outputs;
        let channels = [(0, 4), (out::POINT_SIZE, 1), (out::CLIP, 8), (out::VARYINGS, d.stride)];
        for (which, (at, n)) in channels.into_iter().enumerate() {
            let (at, n) = (at as usize, n as usize);
            if let Some(to) = kept.room(which, n, from, count) {
                assemble::keep(&left[at..at + n], to);
            }
        }
        from += count as u64;
    }
}

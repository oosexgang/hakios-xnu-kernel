# The engine's core in Rust

Arcturus Engine moves from C++ to Rust a part at a time, behind the interfaces it has. This crate is what has moved.
**It is off unless asked for (`RUST=1`).** One phone has run it, a POCO X5 Pro on 2026-12-25: iOS from RAM for seven minutes, with no
hang and nothing refused; nobody has compared its picture with the C++ engine's.

| Here | In place of | What |
| --- | --- | --- |
| `src/metallib.rs` | `core/metallib.cpp` | An Apple shader library taken apart. Its bytes come from any program, so no read may leave them |
| `src/pm4.rs` | part of `adreno/pm4.cpp` | The Adreno's packet headers, a stream cut into what one indirect buffer takes, and the writer of the packets made here. |
| `src/gpu_lists.rs` | `core/gpu_lists.cpp` | The GPU's memory as lists: which buffer kept for a next time serves a request, which go when there are too many, and each buffer a submission names once |
| `src/pvrtc.rs` | `core/pvrtc.cpp` | PVRTC textures decoded, to the bit what an Apple GPU reads (`make compare-pvrtc RUST=1` on a Mac) |
| `src/layout.rs` | `core/layout.cpp` | Where a texture's bytes lie: pitches, levels, depth and stencil planes; and how much of a program's memory a copy reaches |
| `src/link.rs` | `compiler/link.cpp` | What a vertex stage writes joined to what a fragment stage reads: registers, locations, interpolation |
| `src/rows.rs` | `core/rows.cpp` | Rows of bytes cut into the rectangles the 2D engine copies |
| `src/blend.rs`, `src/float.rs` | `cpu/blend.cpp`, `core/texel.hpp` in part | 32 colours laid on what a target holds, as an attachment's blend has it |
| `src/cover.rs` | `cpu/cover.cpp` | The pixels of a tile that a triangle covers, eight by four at a time or as runs of a row |
| `src/pixels.rs` | `cpu/pixels.cpp` | What a pixel is given by its triangle: its vertices' shares, their change, the depth |
| `src/vertices.rs` | `cpu/vertices.cpp` | A draw's vertex stage over a run of its vertices: which each is, its attributes, what it leaves |
| `src/groups.rs` | `cpu/groups.cpp` | A run of a dispatch's threadgroups: which thread each lane is, and the turns taken at a barrier |
| `src/tile.rs` | `cpu/tile.cpp` | A tile of a pass painted: one call for all its triangles, stages, tests and blends |
| `src/assemble.rs` | `cpu/assemble.cpp` | A draw's indices, its vertices each once, the primitives they make, and the vertices' outputs in rows |
| `src/target.rs` | `cpu/target.cpp` | What a pass draws into: colours laid there by a blend, tested by depth and stencil, washed over whole rows |
| `src/blit.rs` | `cpu/blit.cpp` | A rectangle of pixels written from another: turned, scaled, or each from its samples |
| `src/attributes.rs` | `cpu/attributes.cpp` | What a vertex stage is given of each vertex, out of its buffers |
| `src/exec.rs` | `cpu/exec.cpp` | The shader core: a program's instructions over 32 lanes at a time |
| `src/sample.rs` | `cpu/sample.cpp` | What a texture is asked for: filters, levels, cubes, gathers, loads and stores. The formats in memory stay C++, called by name |
| `src/depth.rs` | `cpu/depth.cpp` | The depth and the stencil test of 32 pixels at once |
| `src/setup.rs` | `cpu/setup.cpp` | Triangles, lines and points clipped and made ready for the processor executor's tiles |
| `src/pass_packets.rs` | `adreno/pass_packets.cpp` | The packets around a pass's draws: how it starts, how what it drew gets into memory, and the 2D engine's fills and copies |
| `src/shader_packets.rs` | `adreno/shader_packets.hpp` | What the packets of a draw and of a dispatch have in common: a stage's program and constants, and their loads |
| `src/dispatch_packets.rs` | `adreno/dispatch_packets.cpp` | A dispatch's packets, from the numbers `compute.cpp` has made of it |
| `src/stage_state.rs` | `adreno/stage_state.cpp` | whether a compiled stage may be drawn or dispatched with: its size, constants, tables, private memory |
| `src/copy_state.rs` | `core/copy_state.cpp` | whether a copy between two textures, scaled, turned or a resolve, may be |
| `src/region.rs` | `core/region.cpp` | whether a region of a texture, and the rows a program has for it, may be copied |
| `src/pass_state.rs` | `core/pass_state.cpp` | whether a pass's attachments may be drawn into, and how much of them |
| `src/clears.rs` | `core/clears.cpp` | what a clear colour comes to in the format it is cleared into |
| `src/texture_state.rs` | `core/texture_state.cpp` | whether the texture bound at a slot is what the stage asks for there |
| `src/dispatch_state.rs` | `core/dispatch_state.cpp` | whether a dispatch's grid, threadgroup and its memory may be |
| `src/draw_state.rs` | `core/draw_state.cpp` | whether a draw's state may be: its viewport, scissor, indices, depth, stencil, blend; what of the target it reaches |
| `src/tile_choice.rs` | `core/tile_choice.cpp` | whether a pass is drawn in tiles or straight into memory: by its draws, its like's, and what the GPU took for those; and which attachments share the tiles' memory |
| `src/draw_buffers.rs` | `adreno/draw_buffers.cpp` | what a draw takes out of its buffers: constants, the fetch of its vertices, the descriptors; a dispatch's constants and device buffers; or why either may not be |
| `src/draw_packets.rs` | `adreno/draw_packets.cpp` | A draw's packets, from the numbers `render.cpp` has made of it |
| `src/tile_packets.rs` | `adreno/tile_packets.cpp` | A pass drawn tile by tile: the binning, and what each tile loads, draws and stores |
| `src/registers.rs` | `adreno/registers.cpp` | What each register written in a pass holds, and a draw's packets without those that change nothing: from a stream, or as `draw_packets.rs` writes them, with no stream between |
| `src/draw_groups.rs` | `adreno/draw_groups.cpp` | A draw's state in draw-state groups, which a tile the draw misses does not read |
| `src/descriptors.rs` | `adreno/descriptors.cpp` | What a texture and a sampler are to the GPU: the words its tables hold |
| `src/packets.rs` | `adreno/packets.hpp` | A register, an event, a wait: what every encoder writes the same way |
| `src/a6xx.rs` | part of `adreno/a6xx.hpp` | The registers and packets those write, by Mesa's names |
| `src/tiles.rs` | part of `adreno/render_gmem.cpp` | How a pass's bins lie in the memory inside the GPU, who has how much of it, first and once it is known what was drawn into; the pixels a draw can touch |
| `src/program.rs` | `verify` in `cpu/exec.cpp`, for a second reader | The processor's program: its instructions, and what a program has to be before anybody reads it |
| `src/spirv.rs` | | A SPIR-V module written section by section, its types and constants each once |
| `src/to_spirv.rs`, `src/to_spirv/` | | That program written down as SPIR-V, for a Vulkan driver to compile. New here: there is no C++ of it |
| `src/ffi.rs` | | What C++ calls, declared in `../core/core_rs.hpp`; the C++ interfaces over it are in `../core/core_rs.cpp` |

## Building and testing

```sh
make rust-test             # the crate's own tests, and clippy
make test RUST=1           # the engine's tests with the Rust parts in, each held to the C++ it came from
make check RUST=1          # and the Metal plug-in's (macOS)
RUST=1 bash userland/darwin/userland/arcturus.sh     # from the repository's top: the plug-in for iOS
```

For the build machine any Rust from 1.88 on should do; it was tried with one, the nightly of 2026-12-24. For iOS it has
to be a nightly with the `rust-src` component: there is no library built beforehand for arm64e, so `core` is compiled with
the crate, out of the sources that component brings. Nothing is downloaded by any of these.

### SPIR-V, held to a GPU

There is no Vulkan driver on the build machine, so a module is checked by going back. Mesa's own reader (`spirv_to_nir`, the
one its Vulkan drivers use) takes it, its validator looks at the result, and the engine compiles that for the processor
and runs it in place of the original (`userland/arcturus/tests/spirv/read_back.cpp`):

```sh
make compare MESA=1 RUST=1                                  # on a Mac: straight, and then through SPIR-V
ARCTURUS_ENGINE_THROUGH_SPIRV=1 make test MESA=1 RUST=1     # the engine's own tests that way
```

It says that a module means what the shader meant. It does not say that some phone's driver takes it.

## Rules

- **A part moves whole and its C++ stays** until a phone has run the Rust one. `userland/arcturus/tests/rust_test.cpp` gives both the
  same bytes, good and spoiled, and wants the same answer, a refusal's words with it.
- **No pointer to a function goes between C++ and Rust, in either direction.** iOS's processes are arm64e, where C++ signs
  such a pointer and checks it at the call. Rust's compiler does neither for this target: a callback would end the
  process on the phone, and pass every test on a Mac. A test of `ffi.rs` looks for one.
- **`unsafe` is in `ffi.rs` alone**, where pointers become slices. The compiler refuses it anywhere else.
- **No dependencies, no allocation, `core` alone.** What needs memory is given it.
- **A border costs a call.** So it is crossed with a whole thing: a draw is one call with a struct of numbers, not one for
  each of its two hundred packets.

## What is next

Of the processor executor, what records a pass and shares it out among the cores (`cpu/render.cpp`) and the compiler of its programs (`cpu/compile.cpp`); the
formats of textures (`cpu/texture.cpp`) stay.
`gpu.cpp` stays: its calculations have moved, and what is left of it is calls of the driver. The compiled stages'
files (`shader_cache.cpp`) wait for a change of the compiler: the cache's key is made of that source and of the headers it
reads (the Makefile's `IOS_CACHE_HEADERS`), so any edit of one has every phone compile its shaders again. Mesa's compiler stays in C, and the plug-in in Objective-C.

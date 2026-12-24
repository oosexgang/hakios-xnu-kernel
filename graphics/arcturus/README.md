<p align="center">
  <img src="assets/banner.jpg" alt="Arcturus Engine Banner" width="100%">
</p>

# Arcturus Engine

Userspace graphics engine for **darwin**: Metal's command model, Apple's shaders and the textures on one side, and on the other an executor that does the work. There are two:

| Executor | What it needs | State |
|---|---|---|
| Adreno | a GPU with the registers of `a6xx.hpp`, today the Adreno 642L | draws the home screen on the POCO X5 Pro |
| The processor | nothing but the phone's cores | agrees with an Apple GPU on a Mac (`make compare`); draws iOS on the POCO X5 Pro with its GPU off, **slowly: 10 to 20 frames a second** |

On the Adreno the engine writes PM4 command streams itself and submits them through the kernel (`iokit_transport.cpp`, `gpu.cpp`), with no Vulkan or OpenGL driver in between.

## A phone without a supported Adreno

The processor's device runs the same shaders, passes, blits and kernels with no GPU at all. On a phone with `metal=1` it is taken when the kernel has started no GPU this engine drives: the kernel's service for it is then not there, and no register is touched to find out.

- `metal_cpu=1` asks for the processor whatever the GPU is, `metal_cpu=0` for the GPU or no device at all;
- in a program: `arcturus_engine_open_processor()`, or `ARCTURUS_ENGINE_PROCESSOR=1` in the environment of one that calls `arcturus_engine_open()`. `ARCTURUS_ENGINE_THREADS=N` sets how many threads it uses.

One full layer of 1080 by 2400, in milliseconds on an Apple M1 Pro (`compare --speed`):

| Layer | Eight cores | One core |
|---|---|---|
| one colour | 0.4 | 0.8 |
| a colour blended | 1.2 | 3.9 |
| a gradient | 1.8 | 9.5 |
| an image | 2.7 | 15 |
| an image tinted and blended | 4.6 | 21 |
| an image with round corners | 7.0 | 28 |
| nine samples a pixel | 27 | 128 |
| nine samples a pixel, half floats (a blur's own format) | | 174 |

A phone's processor is several times slower. On the POCO X5 Pro (`gpu=0 metal=1`, 20 December 2026) a frame of the home screen took 85 to 160 ms, and what moves is not smooth: this is a way to see and use a phone whose GPU has no driver, not a replacement for one.

Colours laid down whole, rows of pixels and images at their own size have short ways of their own. They give the same bytes as the long way: `processor_takes_short_ways_to_the_same_bytes` draws scenes at random both ways (`ARCTURUS_ENGINE_ROUNDS=N` for more of them), and `ARCTURUS_ENGINE_SHORT=0` turns the short ways off.

What keeps it from harming the phone:

- **Heat.** Once a second while it draws, the engine reads `hw.thermal` (it never writes it). Where the kernel slows the cores itself (`thermal=2`) that is left to it, until it can go no slower. Otherwise at `trip` the engine gives up one thread a look, and at `clear` it takes them back one at a time. At `critical` one thread is left. A phone with no thermometer the kernel can read gets half of its cores.
- **A server that keeps dying.** When `backboardd` or `SpringBoard` has started on the processor four times within three minutes, the next start gets no device, and CoreAnimation's own software drawing is used until the next boot.

- **The battery.** On a phone half of the cores draw, unless the boot argument `metal_threads=N` (1 to 16) says otherwise. With all seven the POCO X5 Pro stopped charging on its cable and restarted by itself after three minutes; why is not known. With three it drew about as fast and reached the end of its five minutes.
- **A queue that grows.** A program may commit a frame before the last is drawn, and Metal lets 64 wait. Here a commit waits until two at most are ahead (`Transport::catchUp()`): on the first run on a phone, without that, a touch was seen 18 seconds later.

`metal_fps=1` prints how many command buffers the processor drew, how long each took, with how many threads, what the battery gives meanwhile, and which shaders took the time.

A Mali, a PowerVR or a newer Adreno gets its speed from an executor of its own: a compiler behind `src/compile.hpp` (`Backend`), what its work is made into beside `Recorder` in `cpu.hpp`, and a kernel driver for the chip. None of those exists yet. `target.hpp` says which executor a process uses, and the shader cache keeps the executors' files apart.

---

## Architecture Overview

```
  Application / CoreAnimation / UIKit Frame
                    │
        ┌───────────▼───────────┐
        │  runtime/plugin/*.m   │  Platform plugin, surface & cache coordinator,
        │                       │  shader specialization & stage/fold persistence
        └───────────┬───────────┘
                    │ C ABI (arcturus_engine.h)
        ┌───────────▼───────────┐
        │   Command & Render    │  Adaptive GMEM vs sysmem planner, draw-state
        │ command.cpp/render.cpp│  groups, static state deduplication, UBWC 2D ops
        └───────────┬───────────┘
                    │ AIR → NIR → ir3
        ┌───────────▼───────────┐
        │  Compiler & Linker    │  In-process AIR/NIR frontend + Mesa ir3 backend
        │ compiler.cpp/link.cpp │  & persistent .stage / .kernel / -fold-.stage cache
        └───────────┬───────────┘
                    │ PM4 Type 4 / Type 7 streams
        ┌───────────▼───────────┐
        │   GPU / DRM Transport │  BO pooling (128 MB / 192 MB kernel kept), fence
        │  gpu.cpp / pm4.cpp    │  waiter, GPU recovery & zero-trap telemetry
        └───────────────────────┘
```

---

## Key Capabilities

### 1. Adaptive GMEM Tile & Sysmem Scheduler (`render_gmem.cpp`, `render.cpp`, `render_pass.cpp`, `command_render.cpp`)
- **Dual-Mode Pass Recording**: Records light/unknown passes efficiently without CPU overhead (`peakDraws` hysteresis + draw-tier classification `tier 0..3`) and automatically promotes bandwidth-heavy sysmem passes (`>= 2000 us`) via `CommandQueue::likeVerdict` once hardware completion telemetry confirms tile wins (`13–56` GMEM tiles vs DRAM blending).
- **Zero-Redundancy Draw-State Grouping (`appendGrouped`)**: Extracts static pipeline/pass register groups once per draw signature (`STATICS`), deduplicates unchanged per-draw register packets via a thread-local `Mirror` cache (`value + gen`), and emits compact `CP_SET_DRAW_STATE` packets across binned tiles.
- **Zeroed-Free Hot Table Slabs (`piece(..., zero=false)`)**: Allocates 256-byte aligned descriptor/timestamp slices inside 256 KB write-combined slabs and skips redundant whole-table `memset` over uncached WC memory on hot draw paths and `passStart`.

### 2. In-Process Shader Compiler & Persistent Stage Cache (`compiler.cpp`, `link.cpp`, `runtime/plugin/`)
- Compiles Apple IR (`.metallib` / bitcode) through darwin's AIR-to-NIR frontend and Mesa's `ir3` backend (`tools/mesa/`), linking VS/FS varyings and register allocations natively (`render::link`).
- **Control-Byte Folding & Async Specialization**: Analyses constant-buffer control flow (`arcturus_engine_function_control_bytes`) to fold large uber-shaders (57k+ instruction words) down to compact specialized variants (~64–128 words) on dedicated `QOS_CLASS_USER_INITIATED` specialization queues with lock-free/mutex `_specFast[32]` lookup and `QOS_CLASS_USER_INTERACTIVE` window-server promotion.
- **Persistent `.stage`, `.kernel` & `-fold-.stage` Seed Cache**: Caches both graphics stages and compute kernels (`compileAir`) in memory and on disk by compiler generation and AIR/constant hash, paired with a native iOS 27 `Arcturus Shader Cache` dialog (`Start`/`Hide`) so UI transitions (Lock Screen, Home paging, Control Center glass blur, folders, app launches) start warm without runtime compilation hitches.

### 3. Memory, Surface & UBWC Management (`texture.cpp`, `gpu.cpp`, `runtime/plugin/`)
- **UBWC Compression (`fdl6_layout`)**: Compresses 2D render targets and sampled `RGBA8`/`BGRA8`/`RGBA16Float` textures via flag buffers and hardware 2D engine blits (`compress` / `freshen`).
- **BO & Surface Pooling**: Reuses freed write-combined GPU buffers (`kMaxPoolBytes = 128 MiB`, `kMaxPoolCount = 256`), caches recently bound `IOSurface` mappings (`kRecentSurfaces = 16`), and deduplicates submission BO lists in `Gpu::submit`.
- **Memoryless Target Recycling**: Keeps transient GMEM depth/stencil/color attachments pooled across frames without backing DRAM allocation unless spilled.

### 4. Hardware Validation & Fake GPU Harness (`fake_gpu.hpp`, `tools/`)
- Includes a strict cycle-independent PM4 packet/state interpreter (`fake_gpu.cpp`) verifying every register write, `LOAD_STATE6` preload, texture/sampler descriptor, `RB_MRT`/`SP_FS` linkage, and GPU hang/reset fence semantics on host builds (`x86_64` / `arm64` macOS & Linux).
- `tools/check-a6xx.py` cross-checks 1,652 Adreno A6xx register/field constants directly against Mesa's XML register definitions.

---

## Repository Layout

| Path | Description |
|---|---|
| `assets/` | Project branding & banners (`banner.jpg`, `banner.svg`) |
| `include/arcturus-engine/` | Public C ABI (`arcturus_engine.h`) and internal C++ headers (`a6xx.hpp`, `pm4.hpp`, `gpu.hpp`, `command.hpp`, `render.hpp`, `compute.hpp`, `texture.hpp`, `compiler.hpp`, `target.hpp`, `cpu.hpp`, `kernel.hpp`, `metallib.hpp`, `fake_gpu.hpp`) |
| `src/` | Core C++17 implementation (`render.cpp` a draw's packets, `render_pass.cpp` what lies around the draws, `render_gmem.cpp` the tiles' layout, `command_render.cpp` draws joined into a pass, `command_copy.cpp` copies and fills, `rows.cpp` rows cut into what the 2D engine copies, `pass_packets.cpp` the packets of a pass's start and tail and of the 2D engine's fills and copies, `command.cpp`, `compute.cpp`, `texture.cpp`, `layout.cpp`, `pvrtc.cpp`, `compiler.cpp`, `link.cpp`, `metallib.cpp`, `pm4.cpp`, `gpu.cpp`, `gpu_lists.cpp`, `iokit_transport.cpp`, `c_api.cpp`, `fake_gpu.cpp`), the Adreno's half of the compiler (`compile_adreno.cpp`) and the processor's executor (`cpu_*.cpp`) |
| `runtime/` | Apple OS compositor/graphics runtime layer (the Metal plug-in in `plugin/`, a file a part, `plugin/plugin.h` first; `ArcturusEngine.plist`) and runtime integration checks (`runtime/validation/`) |
| `validation/` | Host unit & regression validation suite (`render_test.cpp`, `a6xx_test.cpp`, `command_test.cpp`, `texture_test.cpp`, `ubwc_test.cpp`, etc.) plus IR/bitcode test fixtures |
| `rust/` | The core's parts that have moved to Rust so far, used with `RUST=1` ([its README](rust/README.md)); not run on a phone yet |
| `helper/` | Rust CLI & library (`arcturus-helper`) for `.stage`/`.kernel` cache inspection, pruning, warmup status, and live log analysis |
| `tools/` | `probe.cpp` (on-device hardware bring-up & microbenchmark probe), `sweep.cpp`, `check-a6xx.py`, `ir3-kernel.cc`, Mesa `ir3` build scripts & patches |

---

## Building & Testing

### Host Unit Tests (macOS / Linux, C++17)
```sh
make test -j4        # Build and execute unit suite against FakeGpu
make check -j4       # Run unit tests + plugin integration tests (macOS)
make test RUST=1     # The same with the core's parts that are in Rust, each compared with its C++
make rust-test       # Those parts' own tests, and clippy
make helper-test     # Run Rust helper unit tests (cargo test)
make helper          # Build release binary of arcturus-helper
make tsan            # Run suite under ThreadSanitizer
make asan            # Run suite under AddressSanitizer
```

`make compare-pvrtc` holds the PVRTC decoder to the GPU of a Mac with Apple silicon, which reads the format itself;
`make compare-texels` holds every format the processor's executor reads, writes and draws into to the same GPU.

On a Mac with a Mesa built for it, `make compare MESA=1` runs the same Metal source on the processor's device and on the Mac's own GPU, and compares expressions, kernels, textures and pictures.

With a host Mesa build (`tools/mk-mesa-host.sh`):
```sh
make test MESA=1 -j4
```

### Target Device Build (iOS / arm64e for darwin)
From the parent kernel workspace (`hakios-gpu`):
```sh
bash ./userland/darwin/userland/arcturus.sh
```
Or standalone with an iOS SDK:
```sh
make ios SDK=/path/to/iPhoneOS16.5.sdk IOS_ARCH=arm64e
```

---

## License & Attribution

Licensed under the **MIT License** (see [LICENSE](LICENSE) and [NOTICE](NOTICE)).  
Hardware register definitions and PM4 encoding conventions are cross-referenced against [Mesa Freedreno](https://gitlab.freedesktop.org/mesa/mesa) (MIT).

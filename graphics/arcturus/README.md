<p align="center">
  <img src="assets/banner.jpg" alt="Arcturus Engine Banner" width="100%">
</p>

# Arcturus Engine

High-throughput userspace GPU execution engine, PM4 command stream compiler, and adaptive tile-memory scheduler targeting Qualcomm Adreno A6xx/A7xx GPUs (validated on Adreno 642L @ 550 MHz, SM7325 / POCO X5 Pro `redwood`) on **hakios**.

Arcturus Engine translates high-level graphics and compute workloads directly into native Adreno PM4 Indirect Buffer streams, driving hardware submission via the kernel DRM/MSM transport (`iokit_transport.cpp` / `gpu.cpp`) without an intermediate Vulkan or OpenGL driver layer.

---

## Architecture Overview

```
  Application / CoreAnimation / UIKit Frame
                    │
        ┌───────────▼───────────┐
        │  ArcturusEngineCA.m   │  Platform plugin, surface & cache coordinator
        │  ArcturusEngine.m     │  Shader specialization & stage/fold persistence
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

### 1. Adaptive GMEM Tile & Sysmem Scheduler (`render.cpp`, `command.cpp`)
- **Dual-Mode Pass Recording**: Records light/unknown passes efficiently without CPU overhead (`peakDraws` hysteresis + draw-tier classification `tier 0..3`) and automatically promotes bandwidth-heavy sysmem passes (`>= 2000 us`) via `CommandQueue::likeVerdict` once hardware completion telemetry confirms tile wins (`13–56` GMEM tiles vs DRAM blending).
- **Zero-Redundancy Draw-State Grouping (`appendGrouped`)**: Extracts static pipeline/pass register groups once per draw signature (`STATICS`), deduplicates unchanged per-draw register packets via a thread-local `Mirror` cache (`value + gen`), and emits compact `CP_SET_DRAW_STATE` packets across binned tiles.
- **Zeroed-Free Hot Table Slabs (`piece(..., zero=false)`)**: Allocates 256-byte aligned descriptor/timestamp slices inside 256 KB write-combined slabs and skips redundant whole-table `memset` over uncached WC memory on hot draw paths and `passStart`.

### 2. In-Process Shader Compiler & Persistent Stage Cache (`compiler.cpp`, `link.cpp`, `ArcturusEngineCA.m`)
- Compiles Apple IR (`.metallib` / bitcode) through hakios's AIR-to-NIR frontend and Mesa's `ir3` backend (`tools/mesa/`), linking VS/FS varyings and register allocations natively (`render::link`).
- **Control-Byte Folding & Async Specialization**: Analyses constant-buffer control flow (`arcturus_engine_function_control_bytes`) to fold large uber-shaders (57k+ instruction words) down to compact specialized variants (~64–128 words) on dedicated `QOS_CLASS_USER_INITIATED` specialization queues with lock-free/mutex `_specFast[32]` lookup and `QOS_CLASS_USER_INTERACTIVE` window-server promotion.
- **Persistent `.stage`, `.kernel` & `-fold-.stage` Seed Cache**: Caches both graphics stages and compute kernels (`compileAir`) in memory and on disk by compiler generation and AIR/constant hash, paired with a native iOS 27 `Arcturus Shader Cache` dialog (`Start`/`Hide`) so UI transitions (Lock Screen, Home paging, Control Center glass blur, folders, app launches) start warm without runtime compilation hitches.

### 3. Memory, Surface & UBWC Management (`texture.cpp`, `gpu.cpp`, `ArcturusEngineCA.m`)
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
| `include/arcturus-engine/` | Public C ABI (`arcturus_engine.h`) and internal C++ headers (`a6xx.hpp`, `pm4.hpp`, `gpu.hpp`, `command.hpp`, `render.hpp`, `compute.hpp`, `texture.hpp`, `compiler.hpp`, `kernel.hpp`, `metallib.hpp`, `fake_gpu.hpp`) |
| `src/` | Core C++17 implementation (`render.cpp`, `command.cpp`, `compute.cpp`, `texture.cpp`, `compiler.cpp`, `link.cpp`, `metallib.cpp`, `pm4.cpp`, `gpu.cpp`, `iokit_transport.cpp`, `c_api.cpp`, `fake_gpu.cpp`) |
| `runtime/` | Apple OS compositor/graphics runtime layer (`ArcturusEngine.m`, `ArcturusEngineCA.m`, `ArcturusEngine.plist`) and runtime integration checks (`runtime/validation/`) |
| `validation/` | Host unit & regression validation suite (`render_test.cpp`, `a6xx_test.cpp`, `command_test.cpp`, `texture_test.cpp`, `ubwc_test.cpp`, etc.) plus IR/bitcode test fixtures |
| `helper/` | Rust CLI & library (`arcturus-helper`) for `.stage`/`.kernel` cache inspection, pruning, warmup status, and live log analysis |
| `tools/` | `probe.cpp` (on-device hardware bring-up & microbenchmark probe), `sweep.cpp`, `check-a6xx.py`, `ir3-kernel.cc`, Mesa `ir3` build scripts & patches |

---

## Building & Testing

### Host Unit Tests (macOS / Linux, C++17)
```sh
make test -j4        # Build and execute unit suite against FakeGpu
make check -j4       # Run unit tests + plugin integration tests (macOS)
make helper-test     # Run Rust helper unit tests (cargo test)
make helper          # Build release binary of arcturus-helper
make tsan            # Run suite under ThreadSanitizer
make asan            # Run suite under AddressSanitizer
```

With a host Mesa build (`tools/mk-mesa-host.sh`):
```sh
make test MESA=1 -j4
```

### Target Device Build (iOS / arm64e for hakios)
From the parent kernel workspace (`hakios-gpu`):
```sh
bash ./darwin/userland/arcturus.sh
```
Or standalone with an iOS SDK:
```sh
make ios SDK=/path/to/iPhoneOS16.5.sdk IOS_ARCH=arm64e
```

---

## License & Attribution

Licensed under the **MIT License** (see [LICENSE](LICENSE) and [NOTICE](NOTICE)).  
Hardware register definitions and PM4 encoding conventions are cross-referenced against [Mesa Freedreno](https://gitlab.freedesktop.org/mesa/mesa) (MIT).

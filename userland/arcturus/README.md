<p align="center">
  <img src="assets/banner.jpg" alt="Arcturus Engine" width="100%">
</p>

# Arcturus Engine

Metal for Darwin on a phone. It takes Metal's commands, Apple's compiled shaders and the textures, and hands them to an executor that does the work:

| Executor | What it needs | State |
|---|---|---|
| Adreno | a GPU with the registers of `a6xx.hpp`, today the Adreno 642L | draws iOS 27 on the POCO X5 Pro |
| The processor | nothing but the phone's cores | agrees with an Apple GPU on a Mac (`make compare`); draws iOS on the POCO X5 Pro with its GPU off, **slowly: 10 to 20 frames a second** |

On the Adreno the engine writes PM4 command streams itself and submits them through the kernel (`iokit_transport.cpp`, `gpu.cpp`), with no Vulkan or OpenGL driver in between.

```
CoreAnimation, UIKit, an application
  metal/plugin/    the MTLDevice Metal loads and its objects
  core/            command buffers, passes, textures; the C interface between the two
  compiler/        Apple's AIR to Mesa's NIR, and the shader cache
  adreno/          NIR to ir3, a pass as PM4 packets, the kernel's GPU driver
  cpu/             NIR to programs for the phone's cores
```

## How it draws

- **In tiles or straight into memory.** Each pass is timed by the GPU, and the next one like it goes whichever way took less
  (`core/tile_choice.cpp`). Passes with many draws or a lot of blending mostly go to tiles.
- **A draw's state is written once.** Registers that already hold a value are not written again (`adreno/registers.cpp`), and
  in tiles a draw's state is in groups that a tile the draw misses does not read (`adreno/draw_groups.cpp`).
- **Shaders are kept.** What was compiled goes into a cache on the disk, by the shader and the compiler's version. A shader
  that branches on constants is compiled again for the values it gets, on a thread of its own; the general one draws until then.
- **Recording has its own thread.** The caller's thread only takes the draw's arguments down.
- **Memory is used again.** Freed buffers are kept, 128 MB at most, and colour targets are compressed (UBWC) where the GPU can.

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

A Mali, a PowerVR or a newer Adreno gets its speed from an executor of its own: a compiler behind `compiler/compile.hpp` (`Backend`), what its work is made into beside `Recorder` in `cpu.hpp`, and a kernel driver for the chip. None of those exists yet. `target.hpp` says which executor a process uses, and the shader cache keeps the executors' files apart.

## Layout

| Path | What |
|---|---|
| `include/arcturus-engine/` | The C interface (`arcturus_engine.h`): all that a program over the engine sees |
| `core/` | The same whoever does the work: Metal's command buffers (`command*.cpp`), textures and their memory, the reader of `.metallib`, PVRTC, the C interface (`c_api.cpp`), and `target.hpp`, which says who does it |
| `compiler/` | Apple's shaders taken in: `air/` reads their bitcode into Mesa's NIR, `compiler.cpp` takes that to the executor's own compiler, `link.cpp` joins two stages, `shader_cache.cpp` keeps what was compiled. `mesa/`: our patches to Mesa |
| `adreno/` | One executor: NIR to ir3 (`compile.cpp`), a draw checked (`render.cpp`) and its packets (`draw_packets.cpp`), what lies around the draws (`render_pass.cpp`, `pass_packets.cpp`), the tiles (`render_gmem.cpp`, `tile_packets.cpp`), what of a draw need not be written again (`registers.cpp`), and a tiled draw's state in groups (`draw_groups.cpp`), dispatches (`compute.cpp`), textures and samplers as the GPU's words (`descriptors.cpp`), the way to the kernel (`iokit_transport.cpp`), and `fake_gpu.cpp`, which runs the packets in a test |
| `cpu/` | The other: NIR to programs of its own (`compile.cpp`), run on the phone's cores (`exec.cpp`); a pass (`render.cpp`): vertices (`attributes.cpp`, `assemble.cpp`, `vertices.cpp`), triangles (`setup.cpp`), then its tiles (`tile.cpp`: `cover.cpp`, `pixels.cpp`, `depth.cpp`, `blend.cpp`, `target.cpp`); dispatches (`groups.cpp`); copies (`blit.cpp`), textures (`texture.cpp`, `sample.cpp`) |
| `vulkan/` | A third: the processor's programs as SPIR-V (`shader.cpp`) and Metal's commands as a stream of records (`recorder.cpp`, `stream.hpp`), which `driver/` carries out with the phone's own Vulkan driver, in this process or in another. Only a driver written for the tests has run it: no real one yet, and no phone |
| `metal/` | The plug-in Metal loads: `plugin/`, a file a part, `plugin.h` first |
| `rust/` | The parts that have moved to Rust, used with `RUST=1` ([its README](rust/README.md)). The POCO X5 Pro runs with them |
| `helper/` | `arcturus-helper`, a program that looks into the shader caches and the logs |
| `tests/` | The engine's tests (`make test`); `plugin/`, the plug-in's on a Mac; `metal/`, comparisons with a Mac's own GPU; `shaders/` and `fixtures/`, our own shaders and what they compile to |
| `tools/` | Mesa's builds (`mk-mesa.sh` for the phone, `mk-mesa-host.sh` for this machine), `probe.cpp` for a phone's GPU, `sweep.cpp`, `check-a6xx.py` |

## Through Vulkan

For a GPU the engine has no packets for (Mali, PowerVR, Xclipse) it can use the Vulkan 1.1 driver the phone came with.

- The stream (`vulkan/stream.hpp`) speaks Metal: formats, blend factors and functions are Metal's numbers. Only `vulkan/driver/` knows Vulkan's, and it builds with that header and `shader.hpp` alone, so that it can live in a process of its own beside the vendor's driver.
- The driver believes nothing in a stream: each name, length, place, format and state is checked before Vulkan hears of it. A shader is the exception, since only the vendor's driver can judge one: whoever plays for several processes gives each a device.
- What a GPU lacks is refused by name (`Caps`, `ShaderNeeds`), not drawn wrong.
- The driver may be in another process, as it is on a phone, where only Android's programs can load it. `wire.hpp` is what the engine asks of that process, `remote.cpp` its end, `driver/serve.cpp` the other (`gsi/gpud/vulkan.cpp` there). The tests and `compare` run that way too with `ARCTURUS_ENGINE_THROUGH_VULKAN=2`.
- A SIMD-group has the lanes the GPU gives it. 32 are asked for, as on Apple's GPUs; a Mali has 16, and then `threadExecutionWidth` and `[[threads_per_simdgroup]]` say 16. Metal promises no width, but a program that counts on 32 without asking comes out wrong there. Each shader names the operations it needs, and only what the driver lacks is refused.
- A shader writes BGRA8 as RGBA8 with red and blue changed over where the driver has no storage image of BGRA (`shader.hpp`, `kTurned`).
- `ARCTURUS_ENGINE_CAPTURE=FILE` has `compare` write down what it gave the driver and what came of it, for the least of phones. `vulkan/driver/replay.cpp` does it again on a real one and compares: `gsi/try-gpu.sh`.
- `tests/vulkan/` is a Vulkan driver for the tests: it holds every call to the specification (layouts, waits, lifetimes, limits), reads the SPIR-V back with Mesa and draws on the processor. `ARCTURUS_ENGINE_THROUGH_VULKAN=1` sends the engine's tests and the comparison with a Mac's GPU through it. `ARCTURUS_ENGINE_ROUNDS=N` sets how many damaged streams `vulkan_believes_no_stream` plays.

## Building and testing

```sh
make test -j4        # the engine's tests, against a GPU played by the test (adreno/fake_gpu.cpp)
make check -j4       # those and the plug-in's, on a Mac
make test RUST=1     # with the parts in Rust, each held to its C++
make rust-test       # those parts' own tests, and clippy
make helper          # arcturus-helper; make helper-test for its tests
```

`MESA=1` adds the compiler, once `tools/mk-mesa-host.sh` has built Mesa for this machine. Then, on a Mac:

```sh
make compare MESA=1 RUST=1   # the same scenes drawn here and by the Mac's GPU: directly, through SPIR-V, through Vulkan
make compare-pvrtc           # the PVRTC decoder against that GPU
make compare-texels          # every format the processor's executor reads, writes and draws into
```

`tools/check-a6xx.py` holds the numbers of `a6xx.hpp` to Mesa's register files.

For the phone, from the repository's top:

```sh
userland/darwin/userland/arcturus.sh
```

or the library alone: `make ios SDK=/path/to/iPhoneOS16.5.sdk IOS_ARCH=arm64e`.

## License

MIT ([LICENSE](LICENSE)). The registers and packets are Mesa's, MIT too: [NOTICE](NOTICE).

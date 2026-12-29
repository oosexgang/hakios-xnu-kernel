// What C++ calls of the parts of the core that are in Rust (rust/src/ffi.rs, which this has to match).
//
// SPDX-License-Identifier: MIT
//
// No pointer to a function goes over this border in either direction: on arm64e C++ signs one and Rust does not.
#pragma once
#ifdef GPU_RUST

#include <cstddef>
#include <cstdint>

namespace gpu::engine {
struct PooledBo;      // (gpu.hpp)
struct MsmSubmitBo;
struct StageOutput;   // (render.hpp)
struct StageInput;
struct Linkage;
struct ColorBlend;
struct KernelTexture;
namespace rows {
struct Cut;           // (rows.hpp)
struct Piece;
}  // namespace rows
namespace render {
struct Rows;          // (render.hpp)
}
namespace pass_packets {
struct Settle;        // (pass_packets.hpp)
struct Fill;
struct Copy;
}  // namespace pass_packets
namespace descriptors {
struct View;          // (descriptors.hpp)
struct Sampling;
}  // namespace descriptors
namespace dispatch_packets {
struct Dispatch;      // (dispatch_packets.hpp)
}
namespace draw_packets {
struct Draw;          // (draw_packets.hpp)
struct VertexFetch;
}
namespace stage_state {
struct State;         // (stage_state.hpp)
struct Private;
struct Refusal;
}
namespace clears {
struct Channels;      // (clears.hpp)
}
namespace copy_state {
struct State;         // (copy_state.hpp)
}
namespace region {
struct State;         // (region.hpp)
}
namespace pass_state {
struct State;         // (pass_state.hpp)
struct Window;
struct Refusal;
}  // namespace pass_state
namespace texture_state {
struct Bound;         // (texture_state.hpp)
struct Refusal;
}
namespace dispatch_state {
struct State;         // (dispatch_state.hpp)
struct Refusal;
}
namespace tile_choice {
struct Pass;          // (tile_choice.hpp)
struct Times;
struct Peak;
struct Touched;
struct Colors;
struct Share;
}
namespace draw_state {
struct State;         // (draw_state.hpp)
struct Window;
struct Refusal;
}
namespace draw_buffers {
struct Vertices;      // (draw_buffers.hpp)
struct Draw;
struct Taken;
struct Dispatch;
struct DispatchTaken;
struct Refusal;
}
namespace draw_groups {
struct Groups;        // (draw_groups.hpp)
struct How;
struct Done;
}
namespace registers {
struct Held;          // (registers.hpp)
}
namespace render {
struct Seen;          // (gmem_tiles.hpp)
}
namespace tile_packets {
struct Tiles;         // (tile_packets.hpp)
}
namespace cpu {
struct Batch;         // (cpu/cpu.hpp)
struct TextureView;
}
namespace cpu::setup {
struct Draw;          // (cpu/setup.hpp)
struct Room;
struct Tri;
}  // namespace cpu::setup
namespace cpu::cover {
struct Rect;          // (cpu/cover.hpp)
struct Block;
struct Run;
}  // namespace cpu::cover
namespace cpu::blend {
struct How;           // (cpu/blend.hpp)
}
namespace cpu::tile {
struct Pass;          // (cpu/tile.hpp)
struct Item;
}  // namespace cpu::tile
namespace cpu::vertices {
struct Draw;          // (cpu/vertices.hpp)
struct Rows;
}  // namespace cpu::vertices
namespace cpu::groups {
struct Dispatch;      // (cpu/groups.hpp)
struct Plan;
struct Room;
}  // namespace cpu::groups
namespace cpu::assemble {
struct Indices;       // (cpu/assemble.hpp)
}  // namespace cpu::assemble
namespace cpu::target {
struct Target;        // (cpu/target.hpp)
struct Wash;
}  // namespace cpu::target
namespace cpu::blit {
struct Blit;          // (cpu/blit.hpp)
}  // namespace cpu::blit
namespace cpu::attributes {
struct Attribute;     // (cpu/attributes.hpp)
}  // namespace cpu::attributes
namespace cpu::pixels {
struct Quads;         // (cpu/pixels.hpp)
struct Values;
}  // namespace cpu::pixels
namespace cpu::depth {
struct Tests;         // (cpu/depth.hpp)
}
namespace vulkan {
struct ShaderOptions;   // (vulkan/shader.hpp)
struct ShaderUses;
}  // namespace vulkan
}  // namespace gpu::engine

extern "C" {

// a library's header and how far its functions have been read (metallib.rs: Library); nothing in it is C++'s to read
// but the version
struct gpu_rs_library {
    uint64_t entry, list_end, modules, modules_size;
    uint32_t left;
    uint16_t version[2];
};
struct gpu_rs_function {
    const uint8_t* name;   // in the file, NAME_SIZE bytes and no zero after them
    size_t name_size;
    uint64_t module_offset, module_size;
    uint16_t air[4];
    uint8_t kind;
};
// what gmemTiles and gmemShare work on of a GmemPlan (tiles.rs: Plan)
struct gpu_rs_bin {
    uint32_t base, room, bpp;
};
struct gpu_rs_plan {
    gpu_rs_bin colour[8], depth, stencil;
    uint32_t unplanned, square, x0, y0, bin_w, bin_h, cols, rows;
};
static_assert(sizeof(gpu_rs_plan) == 152, "rust/src/tiles.rs");
// a format as a texture's layout asks of it, a level and a plane (layout.rs: Format, Level, Plane)
struct gpu_rs_format {
    uint32_t bytes, block_w, block_h, depth, stencil;
};
struct gpu_rs_level {
    uint64_t offset, pitch;
    uint32_t width, height;
};
struct gpu_rs_plane {
    uint64_t pitch, bytes;
};
// the two stages of a link (ffi.rs: RsStages)
struct gpu_rs_stages {
    const gpu::engine::StageOutput* outputs;
    const gpu::engine::StageInput* inputs;
    const uint32_t* colors;
    uint32_t output_count, input_count, color_count, total_in, position, point_size;
};
static_assert(sizeof(gpu_rs_stages) == 48, "rust/src/ffi.rs");
static_assert(sizeof(gpu_rs_format) == 20 && sizeof(gpu_rs_level) == 24 && sizeof(gpu_rs_plane) == 16, "rust/src/layout.rs");
static_assert(sizeof(gpu_rs_library) == 40 && offsetof(gpu_rs_library, version) == 36, "rust/src/metallib.rs");
static_assert(sizeof(gpu_rs_function) == 48 && offsetof(gpu_rs_function, air) == 32 && offsetof(gpu_rs_function, kind) == 40,
              "rust/src/ffi.rs");

// 0, or a refusal's number. SLICE and SLICE_SIZE: which of the bytes are the thin library, given to every call below
int32_t gpu_rs_metallib_open(const uint8_t* data, size_t size, size_t* slice, size_t* slice_size, gpu_rs_library* library);
// 0, -1 after the last, or a refusal's number
int32_t gpu_rs_metallib_next(const uint8_t* data, size_t size, gpu_rs_library* library, gpu_rs_function* out);
const char* gpu_rs_metallib_why(int32_t refusal);
bool gpu_rs_metallib_bitcode(const uint8_t* data, size_t size, uint64_t module, uint64_t module_size, uint64_t* at, uint64_t* length);
// where the run of whole packets from START on ends: at most MAX words on
size_t gpu_rs_pm4_run_end(const uint32_t* words, size_t count, size_t start, size_t max);

// which of POOL's COUNT buffers serves WANT bytes with FLAGS; COUNT where none does
size_t gpu_rs_pool_pick(const gpu::engine::PooledBo* pool, size_t count, uint64_t want, uint32_t flags);
// how many of the oldest go, of a pool of BYTES, for no more than MOST_BYTES and MOST buffers to stay
size_t gpu_rs_pool_surplus(const gpu::engine::PooledBo* pool, size_t count, uint64_t bytes, uint64_t most_bytes, size_t most);
// BOS with each buffer once; how many are left. TABLE: SLOTS zeroes, a power of two of them and at least 2 * COUNT
size_t gpu_rs_submit_merge(gpu::engine::MsmSubmitBo* bos, size_t count, uint32_t* table, size_t slots);

// a W x H level of PVRTC1, BPP bits a texel: the blocks it reaches, and its texels. False: too few of either, none written
size_t gpu_rs_pvrtc_blocks_reached(uint32_t w, uint32_t h, uint32_t bpp);
bool gpu_rs_pvrtc_decode(const uint8_t* blocks, size_t count, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba, size_t texels);

// a pass's bins over AREA (x, y, x, y, the last ones inside), and GMEM below TOP given to the attachments in TOUCHED
bool gpu_rs_gmem_tile(gpu_rs_plan* plan, const uint32_t area[4]);
void gpu_rs_gmem_first_shares(gpu_rs_plan* plan, uint32_t top);
bool gpu_rs_draw_area(const gpu::engine::render::Seen* seen, uint32_t area[4]);
bool gpu_rs_gmem_share(gpu_rs_plan* plan, uint32_t touched, uint32_t top);

// layout.hpp's, one for one
uint64_t gpu_rs_layout_pitch(gpu_rs_format format, uint32_t width);
gpu_rs_level gpu_rs_layout_level(gpu_rs_format format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level);
gpu_rs_level gpu_rs_layout_depth_level(gpu_rs_format format, uint32_t width, uint32_t height, uint32_t level);
uint64_t gpu_rs_layout_bytes(gpu_rs_format format, uint32_t width, uint32_t height, uint32_t levels);
gpu_rs_plane gpu_rs_layout_depth_plane(uint32_t bytes, uint32_t width, uint32_t height, uint32_t samples);
gpu_rs_plane gpu_rs_layout_stencil_plane(uint32_t width, uint32_t height, uint32_t samples);
bool gpu_rs_layout_reach(uint64_t rows, uint64_t row, uint64_t bytes_per_row, uint64_t images, uint64_t bytes_per_image, uint64_t* out);

// the link in OUT and 0 in refused[0], or link.hpp's LinkRefusal in REFUSED and OUT as it was
void gpu_rs_link(const gpu_rs_stages* stages, gpu::engine::Linkage* out, uint32_t refused[3]);

// blend.hpp's, one for one
void gpu_rs_blend_colours(const gpu::engine::cpu::blend::How* h, const uint32_t (*color)[32], const uint32_t (*second)[32], const uint32_t (*dst)[32],
                               uint32_t (*out)[32]);
void gpu_rs_blend_words(const gpu::engine::cpu::blend::How* h, bool bgra, const uint32_t (*color)[32], const uint32_t (*second)[32], uint32_t* raw);
// cpu.hpp's run(): 0 at the end, 1 at a barrier; and what it calls for a texture's formats: texels into OUT, TEXELS into them, and the two of one in planes
uint32_t gpu_rs_run(gpu::engine::cpu::Batch* b);
void gpu_cpp_decode(const gpu::engine::cpu::TextureView* t, const uint64_t* at, uint32_t mask, uint32_t (*out)[32]);
void gpu_cpp_encode(const gpu::engine::cpu::TextureView* t, const uint64_t* at, uint32_t mask, const uint32_t (*texels)[32]);
void gpu_cpp_planes(const gpu::engine::cpu::TextureView* t, gpu::engine::cpu::TextureView* two);
// blit.hpp's, and what it calls for the formats it does not read itself: texels at BASE + AT
void gpu_rs_blit(const gpu::engine::cpu::blit::Blit* b, uint32_t first, uint32_t last);
void gpu_cpp_texels(uint32_t format, const uint8_t* base, const uint64_t* at, uint32_t mask, uint32_t (*out)[32]);
void gpu_cpp_put_texels(uint32_t format, uint8_t* base, const uint64_t* at, uint32_t mask, uint32_t channels, const uint32_t (*texels)[32]);
// target.hpp's
void gpu_rs_lay(const gpu::engine::cpu::target::Target* t, const gpu::engine::cpu::blend::How* h, const gpu::engine::cpu::pixels::Quads* q, uint32_t samples, uint32_t s, uint32_t mask,
                     const uint32_t (*color)[32], const uint32_t (*second)[32]);
void gpu_rs_held(const gpu::engine::cpu::target::Target* t, const gpu::engine::cpu::pixels::Quads* q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t (*out)[32]);
uint32_t gpu_rs_test(const gpu::engine::cpu::target::Target* depth, const gpu::engine::cpu::target::Target* stencil, const gpu::engine::cpu::depth::Tests* t, bool writes,
                          const gpu::engine::cpu::pixels::Quads* q, uint32_t samples, uint32_t s, uint32_t mask, const float* z);
void gpu_rs_mix(const gpu::engine::cpu::target::Target* t, const gpu::engine::cpu::blend::How* h, const uint32_t (*color)[32], gpu::engine::cpu::target::Wash* w);
void gpu_rs_wash(const gpu::engine::cpu::target::Target* t, const gpu::engine::cpu::target::Wash* w, const gpu::engine::cpu::cover::Rect* r);
// tile.hpp's, and what it calls
void gpu_rs_tile(const gpu::engine::cpu::tile::Pass* pass, uint32_t tx, uint32_t ty, const gpu::engine::cpu::tile::Item* list, size_t count, uint32_t* slots, uint8_t* scratch);
void gpu_cpp_spent(const char* name, uint64_t shaded);
// vertices.hpp's, and groups.hpp's
void gpu_rs_vertices(const gpu::engine::cpu::vertices::Draw* d, uint64_t first, uint64_t last, uint32_t* slots, uint8_t* scratch, gpu::engine::cpu::vertices::Rows* rows, bool fresh);
void gpu_rs_groups(const gpu::engine::cpu::groups::Dispatch* d, const gpu::engine::cpu::groups::Plan* plan, uint64_t first, uint64_t last, const gpu::engine::cpu::groups::Room* room);
// assemble.hpp's, one for one
bool gpu_rs_read_indices(const gpu::engine::cpu::assemble::Indices* in, uint32_t* out, uint32_t* range);
uint32_t gpu_rs_once(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t* range, uint32_t* places, size_t room, uint32_t* vertices);
size_t gpu_rs_primitives(uint32_t kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out, size_t room);
void gpu_rs_keep(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to);
// attributes.hpp's
void gpu_rs_attribute(const gpu::engine::cpu::attributes::Attribute* f, const uint32_t* element, uint32_t count, uint32_t (*out)[32]);
// pixels.hpp's, one for one
void gpu_rs_pixels_lines(const gpu::engine::cpu::pixels::Quads* q, float sx, float sy, gpu::engine::cpu::pixels::Values* v);
void gpu_rs_pixels_depths(const gpu::engine::cpu::pixels::Quads* q, const gpu::engine::cpu::pixels::Values* v, float low, float high, float* z);
void gpu_rs_pixels_correct(const gpu::engine::cpu::pixels::Quads* q, bool moves, gpu::engine::cpu::pixels::Values* v);
// depth.hpp's
uint32_t gpu_rs_depth(const gpu::engine::cpu::depth::Tests* t, uint32_t mask, uint32_t front, const float* z, const float* was, uint8_t* stencil);
// cover.hpp's, one for one
uint32_t gpu_rs_cover_blocks(const gpu::engine::cpu::setup::Tri* t, const gpu::engine::cpu::cover::Rect* r, uint32_t samples,
                                  gpu::engine::cpu::cover::Block* out);
bool gpu_rs_cover_runs(const gpu::engine::cpu::setup::Tri* t, const gpu::engine::cpu::cover::Rect* r, gpu::engine::cpu::cover::Run* out);
// setup.hpp's
uint32_t gpu_rs_setup(const gpu::engine::cpu::setup::Draw* draw, uint32_t from, uint32_t to, gpu::engine::cpu::setup::Room* room);
// rows.hpp's, one for one
void gpu_rs_rows_cut(uint64_t from, uint64_t to, uint64_t from_pitch, uint64_t to_pitch, uint64_t width, uint32_t height, uint32_t bytes,
                          gpu::engine::rows::Cut* out);
bool gpu_rs_rows_next(gpu::engine::rows::Cut* cut, gpu::engine::rows::Piece* out);

// draw_packets.hpp's write: the draw's own words into the ROOM at TO and those apart into the APART_ROOM at APART, how many
// of each -- more than there is room for: asked again with more
size_t gpu_rs_draw(uint32_t* to, size_t room, uint32_t* apart, size_t apart_room, size_t* apart_size, const gpu::engine::draw_packets::Draw* draw);
// stage_state.hpp's, one for one, the answer in REFUSED
void gpu_rs_stage_check(const gpu::engine::stage_state::State* s, gpu::engine::stage_state::Refusal* refused);
void gpu_rs_private_check(const gpu::engine::stage_state::Private* p, gpu::engine::stage_state::Refusal* refused);
// clears.hpp's
void gpu_rs_clear_colour(gpu::engine::clears::Channels of, const double* from, double* to);
// copy_state.hpp's: a Refusal::What
uint32_t gpu_rs_copy_check(const gpu::engine::copy_state::State* s);
// region.hpp's: a Refusal::What
uint32_t gpu_rs_region_check(const gpu::engine::region::State* s);
// pass_state.hpp's, the answer in REFUSED
void gpu_rs_pass_check(const gpu::engine::pass_state::State* s, gpu::engine::pass_state::Window* window, gpu::engine::pass_state::Refusal* refused);
// texture_state.hpp's, the answers in REFUSED
void gpu_rs_texture_check_target(const gpu::engine::KernelTexture* asked, uint32_t samples, gpu::engine::texture_state::Refusal* refused);
void gpu_rs_texture_check(const gpu::engine::KernelTexture* asked, uint32_t at, const gpu::engine::texture_state::Bound* bound,
                               gpu::engine::texture_state::Refusal* refused);
// dispatch_state.hpp's, the answer in REFUSED
void gpu_rs_dispatch_check(const gpu::engine::dispatch_state::State* s, gpu::engine::dispatch_state::Refusal* refused);
// tile_choice.hpp's, one for one
uint32_t gpu_rs_tile_weight(uint32_t draws, uint32_t reading, uint32_t bar);
uint32_t gpu_rs_tile_bar(const gpu::engine::tile_choice::Pass* p);
bool gpu_rs_tile_may_promote(const gpu::engine::tile_choice::Pass* p);
uint32_t gpu_rs_tile_way(const gpu::engine::tile_choice::Pass* p);
bool gpu_rs_tile_tiles(const gpu::engine::tile_choice::Pass* p, uint32_t weight);
uint64_t gpu_rs_tile_like_key(uint64_t kind, uint32_t ordinal, uint32_t weight);
bool gpu_rs_tile_verdict(gpu::engine::tile_choice::Times* t);
bool gpu_rs_tile_prefers(gpu::engine::tile_choice::Times* t);
void gpu_rs_tile_timed(gpu::engine::tile_choice::Times* t, bool tiles, double us);
void gpu_rs_tile_weighed(gpu::engine::tile_choice::Peak* p, uint32_t weight);
void gpu_rs_tile_touched(gpu::engine::tile_choice::Touched* t, uint32_t colors);
uint32_t gpu_rs_tile_likely(const gpu::engine::tile_choice::Touched* t);
void gpu_rs_tile_share(const gpu::engine::tile_choice::Touched* t, const gpu::engine::tile_choice::Colors* c, bool keepDead,
                            gpu::engine::tile_choice::Share* share);
// draw_state.hpp's, one for one, the answer in REFUSED
void gpu_rs_draw_check(const gpu::engine::draw_state::State* s, gpu::engine::draw_state::Window* window, gpu::engine::draw_state::Refusal* refused);
void gpu_rs_blend_check(const gpu::engine::ColorBlend* b, bool floats, bool given, bool second, gpu::engine::draw_state::Refusal* refused);
// draw_buffers.hpp's, one for one, the answer in REFUSED
void gpu_rs_draw_fetch(const gpu::engine::draw_buffers::Vertices* v, gpu::engine::draw_packets::VertexFetch* fetch, gpu::engine::draw_buffers::Refusal* refused);
void gpu_rs_dispatch_take(const gpu::engine::draw_buffers::Dispatch* d, gpu::engine::draw_buffers::DispatchTaken* out, uint32_t* words,
                               gpu::engine::draw_buffers::Refusal* refused);
void gpu_rs_draw_take(const gpu::engine::draw_buffers::Draw* draw, gpu::engine::draw_buffers::Taken* out, gpu::engine::draw_packets::VertexFetch* fetch,
                           uint32_t* words, gpu::engine::draw_buffers::Refusal* refused);
// tile_packets.hpp's write: how many words it is, whole where that is within ROOM
size_t gpu_rs_tiles(uint32_t* to, size_t room, const gpu::engine::tile_packets::Tiles* tiles);
// registers.hpp's appendChanged of the COUNT words at FROM: how many words it is, never more than 1 + 2 * COUNT
size_t gpu_rs_changed(uint32_t* to, size_t room, const uint32_t* from, size_t count, gpu::engine::registers::Held* held, bool* forgot);
// ...and of a draw's own packets (draw_packets.hpp's mostOf)
size_t gpu_rs_changed_draw(uint32_t* to, size_t room, const gpu::engine::draw_packets::Draw* draw, gpu::engine::registers::Held* held, bool* forgot);
// descriptors.hpp's sampled and stored, and its sampler: 16 words and 4
void gpu_rs_texture_words(const gpu::engine::descriptors::View* view, bool stored, uint32_t* to);
void gpu_rs_sampler_words(const gpu::engine::descriptors::Sampling* sampling, uint32_t* to);
// dispatch_packets.hpp's write: how many words it is, whatever ROOM there was
size_t gpu_rs_dispatch(uint32_t* to, size_t room, const gpu::engine::dispatch_packets::Dispatch* dispatch);
// draw_groups.hpp's append: how many words the stream's are, never more than mostOfStream(COUNT)
size_t gpu_rs_draw_groups(uint32_t* to, size_t room, const uint32_t* from, size_t count, gpu::engine::draw_groups::Groups* groups, uint32_t* slots,
                               size_t slot, uint32_t* place, size_t place_room, uint64_t gpu, const gpu::engine::draw_groups::How* how,
                               gpu::engine::draw_groups::Done* done);
size_t gpu_rs_draw_groups_draw(uint32_t* to, size_t room, const gpu::engine::draw_packets::Draw* draw, gpu::engine::draw_groups::Groups* groups,
                                    uint32_t* slots, size_t slot, uint32_t* place, size_t place_room, uint64_t gpu,
                                    const gpu::engine::draw_groups::How* how, gpu::engine::draw_groups::Done* done);
// pass_packets.hpp's, one for one: the packets into the ROOM words at TO, and how many words they are -- more than ROOM
// where they did not fit
size_t gpu_rs_pass_start(uint32_t* to, size_t room, uint32_t width, uint32_t height, uint64_t border, uint32_t what);
size_t gpu_rs_pass_tail(uint32_t* to, size_t room, uint64_t table, uint32_t what);
size_t gpu_rs_pass_flush(uint32_t* to, size_t room, uint64_t table, bool cache);
size_t gpu_rs_settle(uint32_t* to, size_t room, const gpu::engine::pass_packets::Settle* after);
size_t gpu_rs_fill(uint32_t* to, size_t room, const gpu::engine::pass_packets::Fill* fill, const gpu::engine::pass_packets::Settle* after);
size_t gpu_rs_copy(uint32_t* to, size_t room, const gpu::engine::pass_packets::Copy* copy, const gpu::engine::pass_packets::Settle* after);
// (as many rectangles as fit, from AT on: zeros at first, then what the call before left. MORE: there may be others)
struct gpu_rs_rows_at {
    uint64_t words[10];
};
size_t gpu_rs_rows(uint32_t* to, size_t room, const gpu::engine::render::Rows* copies, size_t count, gpu_rs_rows_at* at, bool* more);

// a program for the processor (cpu/cpu.hpp) verified: 0, or what is wrong with it (rust/src/program.rs: Fault) and where
uint32_t gpu_rs_program_fault(const uint32_t* words, size_t count, uint32_t* at);

// ...and written down as SPIR-V (rust/src/to_spirv.rs; vulkan/shader.hpp is what the engine calls)
constexpr size_t GPU_RS_SPIRV_SLOT = 76, GPU_RS_SPIRV_CONSTANT = 12;   // bytes each
struct gpu_rs_spirv_memory {
    void *slots, *constants;
    uint32_t* out;
    size_t slot_count, constant_count, out_count;
};
bool gpu_rs_spirv_room(const uint32_t* words, size_t count, size_t* slots, size_t* constants);
uint32_t gpu_rs_spirv(const uint32_t* words, size_t count, const gpu::engine::vulkan::ShaderOptions* options, const struct gpu_rs_spirv_memory* room,
                           size_t* length, gpu::engine::vulkan::ShaderUses* uses, uint32_t* at);

}  // extern "C"

#endif

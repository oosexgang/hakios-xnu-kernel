// What Metal asks of a draw, a dispatch, a copy and a texture bound to one, held against what was given: the same for every
// device that takes its work as jobs, so that each refuses the same work in the same words.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/compute.hpp"
#include "core/render.hpp"
#include "core/texture.hpp"

namespace arcturus::engine::check {

// a pass's size, and of it what a draw's viewport and scissor let it draw into
struct Window {
    uint32_t width = 0, height = 0, samples = 1;
    Scissor scissor{}, drawn{};
};
bool draw(const Program& program, const RenderPass& pass, const Draw& d, const Bindings& vs, Window* window, std::string* why);
// (GROUPS nullptr: known when it runs.) *SHARED: the bytes of threadgroup memory
bool dispatch(const Kernel& k, const uint32_t* groups, const uint32_t local[3], const Bindings& b, uint32_t* shared, std::string* why);
bool blit(const Texture& src, uint32_t srcLevel, render::BlitRect s, const Texture& dst, uint32_t dstLevel, render::BlitRect d, bool linear, uint32_t rotation,
          std::string* why);
// What K reads at texture slot SLOT, nullptr where that is zeros. NULLS: nothing bound is zeros too, as for a draw
bool texture(const Kernel& k, uint32_t slot, const Bindings& b, bool nulls, const Texture** bound, std::string* why);

}  // namespace arcturus::engine::check

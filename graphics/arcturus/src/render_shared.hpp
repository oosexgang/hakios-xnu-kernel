// What a render pass is made of, read the same way by both executors: render.cpp's packets and cpu_render.cpp's tiles.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <utility>

#include "arcturus-engine/render.hpp"

namespace arcturus::engine::render {

constexpr uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
constexpr uint32_t divUp(uint32_t v, uint32_t d) { return (v + d - 1) / d; }

// a pass's colour attachment I, number 0 (RenderPass's own fields) and the others alike
struct Attachment {
    const Texture* texture;
    uint32_t level;
    LoadAction load;
    StoreAction store;
    const double* clearColor;
    uint32_t slice = 0;   // the layer, face or depth plane: its memory is that many slices on (Texture::sliceBytes)
    const Texture* resolve = nullptr;   // its resolveTexture and level (ColorAttachment::resolve)
    uint32_t resolveLevel = 0;
};
inline Attachment attachmentOf(const RenderPass& p, uint32_t i) {
    if (i == 0) return Attachment{p.color0, p.level, p.load, p.store, p.clearColor, p.slice, p.resolve, p.resolveLevel};
    const ColorAttachment& c = p.more[i - 1];
    return Attachment{c.texture, c.level, c.load, c.store, c.clearColor, c.slice, c.resolve, c.resolveLevel};
}
// the pass's window: the smallest of its attachments at their levels
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass);
// whether its attachments are ones Metal and this engine draw into
bool checkTarget(const RenderPass& pass, std::string* why);
// whether every attribute VS reads is described, bound and, where the counts are known, inside its buffer
bool checkAttributes(const Stage& vs, const VertexDescriptor& vd, const Draw& draw, const Bindings& b, std::string* why);

}  // namespace arcturus::engine::render

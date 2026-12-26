// How the engine says no: false, with a sentence naming what it does not serve for whoever asked why.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace arcturus::engine::refusal {

inline std::string n(uint64_t v) { return std::to_string(v); }

// (WHY may be null: a caller that only wants to know whether)
inline bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

}  // namespace arcturus::engine::refusal

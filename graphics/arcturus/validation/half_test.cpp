// src/half.hpp: the processor's own conversion of halves and the one in whole numbers say the same.
#include "../src/half.hpp"

#include <cmath>
#include <cstring>

#include "test.hpp"

using namespace arcturus::engine;

namespace {
uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
}  // namespace

TEST(half_every_one_of_them_goes_there_and_back) {
    uint32_t wrong = 0;
    for (uint32_t h = 0; h < 0x10000; h++) {
        const float f = half::toFloat(h), g = half::fromBits(h);
        if (std::isnan(f) || std::isnan(g)) {
            wrong += !(std::isnan(f) && std::isnan(g) && (h & 0x7fffu) > 0x7c00u && (half::ofFloat(f) & 0x7fffu) > 0x7c00u);
            continue;
        }
        wrong += bits(f) != bits(g) || half::ofFloat(f) != h || colour::halfOf(f) != h;
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(bits(half::toFloat(0x8000)), 0x80000000u);   // (nothing below zero stays below it)
    CHECK_EQ(bits(half::toFloat(0x0001)), bits(0x1p-24f));
}

// Between two halves: the nearer, the even one of two as near, and past the largest infinity
TEST(half_a_float_is_the_nearest) {
    uint32_t wrong = 0;
    for (uint32_t h = 0; h < 0x7bffu; h++) {
        const float a = half::toFloat(h), b = half::toFloat(h + 1), middle = (a + b) / 2;
        const float below = std::nextafterf(middle, 0.0f), above = std::nextafterf(middle, INFINITY);
        for (const auto& [f, want] : {std::pair<float, uint32_t>{below, h}, {above, h + 1}, {middle, h + (h & 1)}}) {
            wrong += half::ofFloat(f) != want || colour::halfOf(f) != want || half::ofFloat(-f) != (want | 0x8000u) || colour::halfOf(-f) != (want | 0x8000u);
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(half::ofFloat(65519.996f), 0x7bffu);
    CHECK_EQ(half::ofFloat(65520.0f), 0x7c00u);
    CHECK_EQ(half::ofFloat(1e-30f), 0u);
}

// The pipelines a phone's driver has compiled, in the driver's own bytes: for the device of the next program that draws the
// same things, and for the next start.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace arcturus::engine::vulkan {

class Compiled {
public:
    // what is known, and its number, which goes up with each change
    std::vector<uint8_t> have(uint64_t* number = nullptr);
    void keep(std::vector<uint8_t> bytes);
    // the next change after NUMBER waited for: for whoever writes it to a file
    void waitPast(uint64_t number);

    // As a file holds it: with its length and a sum, for a driver may do anything with bytes that are not the ones it gave.
    // False: they are not whole, and nothing is taken
    std::vector<uint8_t> file();
    bool take(const std::vector<uint8_t>& file);

    std::mutex adding;   // held by who reads what is known to add to it
    static constexpr size_t kMost = 32 << 20;   // past this it begins anew

private:
    std::mutex lock_;
    std::condition_variable changed_;
    std::vector<uint8_t> bytes_;
    uint64_t number_ = 0;
};

}  // namespace arcturus::engine::vulkan

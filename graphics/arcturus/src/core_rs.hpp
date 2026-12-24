// What C++ calls of the parts of the core that are in Rust (rust/src/ffi.rs, which this has to match).
//
// SPDX-License-Identifier: MIT
//
// No pointer to a function goes over this border in either direction: on arm64e C++ signs one and Rust does not.
#pragma once
#ifdef ARCTURUS_ENGINE_RUST

#include <cstddef>
#include <cstdint>

extern "C" {

// a library's header and how far its functions have been read (metallib.rs: Library); nothing in it is C++'s to read
// but the version
struct arcturus_rs_library {
    uint64_t entry, list_end, modules, modules_size;
    uint32_t left;
    uint16_t version[2];
};
struct arcturus_rs_function {
    const uint8_t* name;   // in the file, NAME_SIZE bytes and no zero after them
    size_t name_size;
    uint64_t module_offset, module_size;
    uint16_t air[4];
    uint8_t kind;
};
static_assert(sizeof(arcturus_rs_library) == 40 && offsetof(arcturus_rs_library, version) == 36, "rust/src/metallib.rs");
static_assert(sizeof(arcturus_rs_function) == 48 && offsetof(arcturus_rs_function, air) == 32 && offsetof(arcturus_rs_function, kind) == 40,
              "rust/src/ffi.rs");

// 0, or a refusal's number. SLICE and SLICE_SIZE: which of the bytes are the thin library, given to every call below
int32_t arcturus_rs_metallib_open(const uint8_t* data, size_t size, size_t* slice, size_t* slice_size, arcturus_rs_library* library);
// 0, -1 after the last, or a refusal's number
int32_t arcturus_rs_metallib_next(const uint8_t* data, size_t size, arcturus_rs_library* library, arcturus_rs_function* out);
const char* arcturus_rs_metallib_why(int32_t refusal);
bool arcturus_rs_metallib_bitcode(const uint8_t* data, size_t size, uint64_t module, uint64_t module_size, uint64_t* at, uint64_t* length);
// where the run of whole packets from START on ends: at most MAX words on
size_t arcturus_rs_pm4_run_end(const uint32_t* words, size_t count, size_t start, size_t max);

}  // extern "C"

#endif

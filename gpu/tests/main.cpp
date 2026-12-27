// GPU_THROUGH_SPIRV=1 (MESA=1 RUST=1): every stage compiled for the processor is written down as SPIR-V, read
// back and run as that.
// GPU_THROUGH_VULKAN=1: the tests of the processor's device run over vulkan/ and the test driver (tests/vulkan/).
#include <cstdlib>
#include <cstring>

#include "test.hpp"
#include "tests/spirv/read_back.hpp"
#include "tests/vulkan/driver.hpp"

int main(int argc, char** argv) {
    int ran = 0;
#if defined(GPU_MESA) && defined(GPU_RUST)
    const char* through = std::getenv("GPU_THROUGH_SPIRV");
    gpu::engine::vulkan::readBack(through != nullptr && *through == '1');
#endif
    for (const test::Case& c : test::cases()) {
        if (argc > 1 && strstr(c.name, argv[1]) == nullptr) {
            continue;
        }
        int before = test::failures();
        c.run();
        std::printf("%s %s\n", test::failures() == before ? "ok  " : "FAIL", c.name);
        ran++;
    }
#if defined(GPU_MESA) && defined(GPU_RUST)
    if (const unsigned wrong = gpu::engine::vulkan::test::complaints()) {
        std::printf("%u calls that Vulkan does not allow\n", wrong);
        test::failures()++;
    }
#endif
    std::printf("%d tests, %d failed checks\n", ran, test::failures());
    return test::failures() == 0 ? 0 : 1;
}

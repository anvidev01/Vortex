#include "harness.hpp"
#include "vortex/platform.hpp"
#include <cstdio>

int main() {
    std::printf("vortex tests -- cache line %zu B, coherence stride %zu B, tsc %llu Hz\n\n",
                vtx::kCacheLine, vtx::kCoherenceStride,
                (unsigned long long)vtx::tsc_hz());
    return t::run();
}

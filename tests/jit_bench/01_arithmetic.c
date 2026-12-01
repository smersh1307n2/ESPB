#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Eight live integer accumulators create sustained register pressure without
 * encoding a target-specific pattern. Unsigned overflow is intentional.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint32_t a = seed ^ 0x243f6a88u;
    uint32_t b = seed + 0x85a308d3u;
    uint32_t c = seed ^ 0x13198a2eu;
    uint32_t d = seed + 0x03707344u;
    uint32_t e = seed ^ 0xa4093822u;
    uint32_t f = seed + 0x299f31d0u;
    uint32_t g = seed ^ 0x082efa98u;
    uint32_t h = seed + 0xec4e6c89u;

    for (uint32_t i = 0; i < iterations; ++i) {
        a = a * 1664525u + 1013904223u;
        b += (a ^ (i * 0x9e3779b9u)) + (c >> 3);
        c = (c ^ b) * 2246822519u;
        d = (d + (a >> 7)) ^ c;
        e = e * 33u + (d ^ i);
        f = (f ^ (e >> 11)) + 0x7f4a7c15u;
        g = (g + (f ^ a)) * 3266489917u;
        h = (h ^ g) + (b >> 5);
    }

    uint64_t result = ((uint64_t)a << 32) | b;
    result ^= ((uint64_t)c << 32) | d;
    result ^= ((uint64_t)e << 32) | f;
    result ^= ((uint64_t)g << 32) | h;
    return result;
}

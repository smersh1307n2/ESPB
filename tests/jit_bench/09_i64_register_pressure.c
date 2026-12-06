#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Keep nine independent 64-bit values live through a loop. This deliberately
 * exceeds the easy pair-register budget on both Xtensa and RV32, exercising
 * I64 pair assignment, pair spills, reloads, and PHI edges in the real JIT.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint64_t a0 = ((uint64_t)seed << 32) | (seed ^ 0x1021u);
    uint64_t a1 = ((uint64_t)(seed + 1u) << 32) | (seed ^ 0x2345u);
    uint64_t a2 = ((uint64_t)(seed + 2u) << 32) | (seed ^ 0x3567u);
    uint64_t a3 = ((uint64_t)(seed + 3u) << 32) | (seed ^ 0x4789u);
    uint64_t a4 = ((uint64_t)(seed + 4u) << 32) | (seed ^ 0x59abu);
    uint64_t a5 = ((uint64_t)(seed + 5u) << 32) | (seed ^ 0x6bcdu);
    uint64_t a6 = ((uint64_t)(seed + 6u) << 32) | (seed ^ 0x7defu);
    uint64_t a7 = ((uint64_t)(seed + 7u) << 32) | (seed ^ 0x8123u);
    uint64_t a8 = ((uint64_t)(seed + 8u) << 32) | (seed ^ 0x9345u);

    for (uint32_t i = 0; i < iterations; ++i) {
        a0 += (a8 ^ (uint64_t)i) + 3u;
        a1 ^= a0 + (a7 ^ (uint64_t)(i + 5u));
        a2 += a1 ^ (uint64_t)(i + 7u);
        a3 ^= a2 + a8;
        a4 += a3 ^ (uint64_t)(i + 11u);
        a5 ^= a4 + a0;
        a6 += a5 ^ (uint64_t)(i + 13u);
        a7 ^= a6 + a1;
        a8 += a7 ^ a3;
    }

    return a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7 ^ a8;
}

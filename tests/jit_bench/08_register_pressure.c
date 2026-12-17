#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Keep both generations live: the original values are consumed only after
 * all redefinitions have completed. This creates a broad straight-line live
 * range without loops, calls, volatile memory, or target-specific intrinsics.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    const uint32_t n = iterations | 1u;
    uint32_t a0 = seed + 0x1021u + n;
    uint32_t a1 = seed ^ 0x2345u ^ n;
    uint32_t a2 = seed + 0x3567u + n;
    uint32_t a3 = seed ^ 0x4789u ^ n;
    uint32_t a4 = seed + 0x59abu + n;
    uint32_t a5 = seed ^ 0x6bcdu ^ n;
    uint32_t a6 = seed + 0x7defu + n;
    uint32_t a7 = seed ^ 0x8123u ^ n;
    uint32_t a8 = seed + 0x9345u + n;
    uint32_t a9 = seed ^ 0xa567u ^ n;
    uint32_t a10 = seed + 0xb789u + n;
    uint32_t a11 = seed ^ 0xc9abu ^ n;

    /* Keep all twelve independent I32 values live until the reduction. */
    uint32_t result = a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^
                      a6 ^ a7 ^ a8 ^ a9 ^ a10 ^ a11;
    return (uint64_t)result;
}

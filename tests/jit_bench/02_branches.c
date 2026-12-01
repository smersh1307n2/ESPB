#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/* Data-dependent branches and loop-carried state; no benchmark-only intrinsics. */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint32_t state = seed | 1u;
    uint32_t high = seed ^ 0x6a09e667u;
    uint32_t low = seed + 0xbb67ae85u;

    for (uint32_t i = 0; i < iterations; ++i) {
        state = state * 1103515245u + 12345u;

        if ((state & 0x80000000u) != 0u) {
            high += state ^ i;
        } else {
            low += (state >> 3) ^ (i * 17u);
        }

        if ((state & 31u) == 0u) {
            state ^= high + 0x3c6ef372u;
        } else if ((state & 7u) == 3u) {
            low ^= state + high;
        }

        if ((i & 7u) == 5u) {
            high = (high << 1) | (high >> 31);
        }
    }

    return ((uint64_t)high << 32) | low;
}

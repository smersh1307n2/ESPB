#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Isolated loop-carried MUL.I32.IMM8 probe. The only operation in the loop
 * body is x *= 3, so timing is not diluted by unrelated arithmetic. The
 * returned value prevents the loop from being discarded.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint32_t value = seed | 1u;
    for (uint32_t i = 0; i < iterations; ++i) {
        value *= 3u;
    }
    return (uint64_t)value;
}

#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

ESPB_BENCH_HOT static uint32_t leaf_mix(uint32_t value, uint32_t salt)
{
    value ^= value >> 15;
    value *= 0x2c1b3c6du;
    value ^= value >> 12;
    value *= 0x297a2d39u;
    return (value ^ (value >> 15)) + salt;
}

ESPB_BENCH_HOT static uint32_t combine_mix(uint32_t left, uint32_t right)
{
    const uint32_t a = leaf_mix(left, 0x9e3779b9u);
    const uint32_t b = leaf_mix(right, 0x7f4a7c15u);
    return (a ^ (b << 7) ^ (b >> 25)) + 0x6a09e667u;
}

/* Exercises ordinary local calls and values live across call boundaries. */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint32_t state = seed;
    uint32_t accumulator = seed ^ 0x3c6ef372u;

    for (uint32_t i = 0; i < iterations; ++i) {
        state = state * 747796405u + 2891336453u;
        const uint32_t value = combine_mix(state ^ i, accumulator + i);
        accumulator = (accumulator << 5) | (accumulator >> 27);
        accumulator += value ^ state;
    }

    return ((uint64_t)accumulator << 32) | state;
}

#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/* Volatile keeps the indexed memory traffic observable in both toolchains. */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    volatile uint32_t values[32];
    for (uint32_t i = 0; i < 32u; ++i) {
        values[i] = seed ^ (i * 0x9e3779b9u);
    }

    uint32_t state = seed;
    uint32_t accumulator = 0;
    for (uint32_t i = 0; i < iterations; ++i) {
        state = state * 1664525u + 1013904223u;
        const uint32_t index = (state >> 27) & 31u;
        const uint32_t previous = values[index];
        const uint32_t updated = previous + state + i;
        values[index] = updated;

        const uint32_t read_index = (index + (i & 15u) + 1u) & 31u;
        accumulator += values[read_index] ^ updated;
    }

    uint32_t tail = 0;
    for (uint32_t i = 0; i < 32u; ++i) {
        tail ^= values[i] + (i * 0x45d9f3bu);
    }
    return ((uint64_t)accumulator << 32) | tail;
}

#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/* Keep the recurrence out of app_main so paired runs exercise real JIT calls. */
ESPB_BENCH_HOT static uint64_t fibonacci(uint32_t n)
{
    uint64_t a = 0;
    uint64_t b = 1;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t next = a + b;
        a = b;
        b = next;
    }
    return a;
}

/* Vary n so the optimizer cannot hoist the helper call out of the loop. */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint64_t accumulator = ((uint64_t)seed << 32) | seed;
    for (uint32_t i = 0; i < iterations; ++i) {
        const uint64_t value = fibonacci(85u + (i & 1u));
        accumulator ^= value + ((uint64_t)(seed + i) * 0x9e3779b97f4a7c15ull);
        accumulator = (accumulator << 9) | (accumulator >> 55);
    }
    return accumulator;
}

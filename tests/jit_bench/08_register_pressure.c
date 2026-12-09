#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Straight-line pressure test: keep twelve independent SSA values live at
 * once, then redefine their bytecode registers while other old values remain
 * live. This deliberately exercises exact operand/result spill locations
 * without requiring loop lowering or a Fibonacci-specific optimization.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    const uint32_t n = iterations | 1u;
    uint32_t a0 = seed + 0x1021u + n;
    uint32_t a1 = seed ^ 0x2345u ^ (n << 1);
    uint32_t a2 = seed + 0x3567u + (n << 2);
    uint32_t a3 = seed ^ 0x4789u ^ (n << 3);
    uint32_t a4 = seed + 0x59abu + (n << 4);
    uint32_t a5 = seed ^ 0x6bcdu ^ (n << 5);
    uint32_t a6 = seed + 0x7defu + (n << 6);
    uint32_t a7 = seed ^ 0x8123u ^ (n << 7);
    uint32_t a8 = seed + 0x9345u + (n << 8);
    uint32_t a9 = seed ^ 0xa567u ^ (n << 9);
    uint32_t a10 = seed + 0xb789u + (n << 10);
    uint32_t a11 = seed ^ 0xc9abu ^ (n << 11);

    a0 += a11 ^ a4;
    a1 ^= a10 + a5;
    a2 += a9 ^ a6;
    a3 ^= a8 + a7;
    a4 += a0 ^ a9;
    a5 ^= a1 + a10;
    a6 += a2 ^ a11;
    a7 ^= a3 + a8;
    a8 += a4 ^ a1;
    a9 ^= a5 + a2;
    a10 += a6 ^ a3;
    a11 ^= a7 + a0;

    return (uint64_t)(a0 ^ a3 ^ a6 ^ a9) +
           (uint64_t)(a1 + a2 + a4 + a5 + a7 + a8 + a10 + a11);
}

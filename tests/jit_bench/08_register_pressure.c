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
    uint32_t a12 = seed + 0xdbcdU + (n << 12);
    uint32_t a13 = seed ^ 0xed0fU ^ (n << 13);
    uint32_t a14 = seed + 0xf123U + (n << 14);
    uint32_t a15 = seed ^ 0x1357U ^ (n << 15);

    const uint32_t o0=a0, o1=a1, o2=a2, o3=a3;
    const uint32_t o4=a4, o5=a5, o6=a6, o7=a7;
    const uint32_t o8=a8, o9=a9, o10=a10, o11=a11;
    const uint32_t o12=a12, o13=a13, o14=a14, o15=a15;

    a0 += o11 ^ o4; a1 ^= o10 + o5;
    a2 += o9 ^ o6;  a3 ^= o8 + o7;
    a4 += o0 ^ o9;  a5 ^= o1 + o10;
    a6 += o2 ^ o11; a7 ^= o3 + o8;
    a8 += o4 ^ o1;  a9 ^= o5 + o2;
    a10 += o6 ^ o3; a11 ^= o7 + o0;
    a12 += o13 ^ o2; a13 ^= o14 + o3;
    a14 += o15 ^ o4; a15 ^= o12 + o5;

    const uint32_t old_mix = o0 ^ o1 ^ o2 ^ o3 ^ o4 ^ o5 ^ o6 ^ o7 ^
                             o8 ^ o9 ^ o10 ^ o11 ^ o12 ^ o13 ^ o14 ^ o15;
    const uint32_t new_mix = a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7 ^
                             a8 ^ a9 ^ a10 ^ a11 ^ a12 ^ a13 ^ a14 ^ a15;
    /* Keep this probe strictly I32: the I64 pair path has its own test. */
    return (uint64_t)(old_mix ^ new_mix);
}

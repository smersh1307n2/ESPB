#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Preserve the first generation of ten I64 values until the final reduction,
 * while redefining every source variable. The old and new generations must
 * overlap, creating real I64 pair pressure in a single straight-line block.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    const uint64_t n = (uint64_t)(iterations | 1u);
    uint64_t a0 = (uint64_t)seed + UINT64_C(0x102100000000) + n;
    uint64_t a1 = (uint64_t)(seed + 1u) + UINT64_C(0x234500000000) + (n << 1);
    uint64_t a2 = (uint64_t)(seed + 2u) + UINT64_C(0x356700000000) + (n << 2);
    uint64_t a3 = (uint64_t)(seed + 3u) + UINT64_C(0x478900000000) + (n << 3);
    uint64_t a4 = (uint64_t)(seed + 4u) + UINT64_C(0x59ab00000000) + (n << 4);
    uint64_t a5 = (uint64_t)(seed + 5u) + UINT64_C(0x6bcd00000000) + (n << 5);
    uint64_t a6 = (uint64_t)(seed + 6u) + UINT64_C(0x7def00000000) + (n << 6);
    uint64_t a7 = (uint64_t)(seed + 7u) + UINT64_C(0x812300000000) + (n << 7);
    uint64_t a8 = (uint64_t)(seed + 8u) + UINT64_C(0x934500000000) + (n << 8);
    uint64_t a9 = (uint64_t)(seed + 9u) + UINT64_C(0xa56700000000) + (n << 9);

    const uint64_t o0=a0, o1=a1, o2=a2, o3=a3, o4=a4;
    const uint64_t o5=a5, o6=a6, o7=a7, o8=a8, o9=a9;

    a0 += o8 ^ o4; a1 ^= o7 + o5;
    a2 += o6 ^ o3; a3 ^= o5 + o1;
    a4 += o0 ^ o7; a5 ^= o2 + o8;
    a6 += o1 ^ o4; a7 ^= o3 + o0;
    a8 += o6 ^ o2; a9 ^= o9 + o5;

    return o0 ^ o1 ^ o2 ^ o3 ^ o4 ^ o5 ^ o6 ^ o7 ^ o8 ^ o9 ^
           a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7 ^ a8 ^ a9;
}

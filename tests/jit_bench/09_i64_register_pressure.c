#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Keep nine independent I64 SSA values live in a straight-line block, then
 * redefine their virtual registers. This exceeds the Xtensa/RV32 pair budget
 * and directly exercises I64 pair spill/reload plus old-use/new-def aliasing.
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

    a0 += a8 ^ a4;
    a1 ^= a7 + a5;
    a2 += a6 ^ a3;
    a3 ^= a5 + a1;
    a4 += a0 ^ a7;
    a5 ^= a2 + a8;
    a6 += a1 ^ a4;
    a7 ^= a3 + a0;
    a8 += a6 ^ a2;

    return a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7 ^ a8;
}

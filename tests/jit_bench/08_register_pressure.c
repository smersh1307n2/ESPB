#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Keep a broad set of independent values live across the loop. This stresses
 * SSA interval allocation and spill/reload handling without relying on a
 * hand-written bytecode sequence or a Fibonacci-specific loop recognizer.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint32_t a0 = seed + 0x1021u, a1 = seed ^ 0x2345u;
    uint32_t a2 = seed + 0x3567u, a3 = seed ^ 0x4789u;
    uint32_t a4 = seed + 0x59abu, a5 = seed ^ 0x6bcdu;
    uint32_t a6 = seed + 0x7defu, a7 = seed ^ 0x8123u;
    uint32_t a8 = seed + 0x9345u, a9 = seed ^ 0xa567u;
    uint32_t a10 = seed + 0xb789u, a11 = seed ^ 0xc9abu;

    for (uint32_t i = 0; i < iterations; ++i) {
        a0 += (a7 ^ i) + 3u;  a1 = (a1 << 3) | (a1 >> 29); a1 += a8;
        a2 ^= a9 + i;         a3 += (a10 ^ (i * 5u));
        a4 = (a4 << 5) | (a4 >> 27); a4 ^= a11;
        a5 += a0 ^ (i + 7u);  a6 ^= a1 + (i * 3u);
        a7 += a2 ^ (i << 1);  a8 ^= a3 + i;
        a9 += a4 ^ (i + 11u); a10 = (a10 << 7) | (a10 >> 25); a10 += a5;
        a11 ^= a6 + (i * 13u);
    }

    uint64_t checksum = (uint64_t)(a0 ^ a3 ^ a6 ^ a9);
    checksum += (uint64_t)(a1 + a2 + a4 + a5 + a7 + a8 + a10 + a11);
    return checksum;
}

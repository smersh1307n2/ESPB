#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Keep twenty independent I64 values live until the final reduction.
 * Only use OR.I64 here: this isolates physical register-pair allocation and
 * spill/reload correctness from arithmetic helper-call lowering.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    uint64_t a0 = (uint64_t)(seed + 1u) | UINT64_C(0x102100000000);
    uint64_t a1 = (uint64_t)(seed + 2u) | UINT64_C(0x234500000000);
    uint64_t a2 = (uint64_t)(seed + 3u) | UINT64_C(0x356700000000);
    uint64_t a3 = (uint64_t)(seed + 4u) | UINT64_C(0x478900000000);
    uint64_t a4 = (uint64_t)(seed + 5u) | UINT64_C(0x59ab00000000);
    uint64_t a5 = (uint64_t)(seed + 6u) | UINT64_C(0x6bcd00000000);
    uint64_t a6 = (uint64_t)(seed + 7u) | UINT64_C(0x7def00000000);
    uint64_t a7 = (uint64_t)(seed + 8u) | UINT64_C(0x812300000000);
    uint64_t a8 = (uint64_t)(seed + 9u) | UINT64_C(0x934500000000);
    uint64_t a9 = (uint64_t)(seed + 10u) | UINT64_C(0xa56700000000);

    uint64_t b0 = (uint64_t)(iterations + 1u) | UINT64_C(0x113700000000);
    uint64_t b1 = (uint64_t)(iterations + 2u) | UINT64_C(0x225900000000);
    uint64_t b2 = (uint64_t)(iterations + 3u) | UINT64_C(0x337b00000000);
    uint64_t b3 = (uint64_t)(iterations + 4u) | UINT64_C(0x449d00000000);
    uint64_t b4 = (uint64_t)(iterations + 5u) | UINT64_C(0x55bf00000000);
    uint64_t b5 = (uint64_t)(iterations + 6u) | UINT64_C(0x66d100000000);
    uint64_t b6 = (uint64_t)(iterations + 7u) | UINT64_C(0x77e300000000);
    uint64_t b7 = (uint64_t)(iterations + 8u) | UINT64_C(0x88f500000000);
    uint64_t b8 = (uint64_t)(iterations + 9u) | UINT64_C(0x990700000000);
    uint64_t b9 = (uint64_t)(iterations + 10u) | UINT64_C(0xaa1900000000);

    return a0 | a1 | a2 | a3 | a4 | a5 | a6 | a7 | a8 | a9 |
           b0 | b1 | b2 | b3 | b4 | b5 | b6 | b7 | b8 | b9;
}

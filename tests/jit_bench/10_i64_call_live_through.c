#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

static volatile uint64_t g_i64_call_sink;

/* A real side effect keeps every local CALL observable and prevents the
   optimizer from deleting or freely reordering the helper-call sequence. */
ESPB_BENCH_HOT static uint64_t call_mix64(uint64_t value, uint32_t salt)
{
    value ^= value >> 29;
    value *= UINT64_C(0x9e3779b185ebca87);
    value ^= (uint64_t)salt << 17;
    value += UINT64_C(0xc2b2ae3d27d4eb4f);
    g_i64_call_sink = value;
    return value;
}

/*
 * Keep nine independent I64 values and every returned I64 live across a
 * sequence of local helper CALLs. This combines the two pressure patterns
 * that the isolated register-pressure and ordinary-call cases cannot cover:
 * 64-bit CALL results, live-through values, physical register pairs and spills.
 */
ESPB_BENCH_HOT uint64_t app_main(uint32_t iterations, uint32_t seed)
{
    const uint32_t n = iterations | 1u;
    const uint64_t a0 = ((uint64_t)(seed + 0u * n) << 32) | (seed ^ 0x1021u);
    const uint64_t a1 = ((uint64_t)(seed + 1u * n) << 32) | (seed ^ 0x2345u);
    const uint64_t a2 = ((uint64_t)(seed + 2u * n) << 32) | (seed ^ 0x3567u);
    const uint64_t a3 = ((uint64_t)(seed + 3u * n) << 32) | (seed ^ 0x4789u);
    const uint64_t a4 = ((uint64_t)(seed + 4u * n) << 32) | (seed ^ 0x59abu);
    const uint64_t a5 = ((uint64_t)(seed + 5u * n) << 32) | (seed ^ 0x6bcdu);
    const uint64_t a6 = ((uint64_t)(seed + 6u * n) << 32) | (seed ^ 0x7defu);
    const uint64_t a7 = ((uint64_t)(seed + 7u * n) << 32) | (seed ^ 0x8123u);
    const uint64_t a8 = ((uint64_t)(seed + 8u * n) << 32) | (seed ^ 0x9345u);

    const uint64_t r0 = call_mix64(a0, seed + 0u);
    const uint64_t r1 = call_mix64(a1, seed + 1u);
    const uint64_t r2 = call_mix64(a2, seed + 2u);
    const uint64_t r3 = call_mix64(a3, seed + 3u);
    const uint64_t r4 = call_mix64(a4, seed + 4u);
    const uint64_t r5 = call_mix64(a5, seed + 5u);
    const uint64_t r6 = call_mix64(a6, seed + 6u);
    const uint64_t r7 = call_mix64(a7, seed + 7u);
    const uint64_t r8 = call_mix64(a8, seed + 8u);

    return (a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7 ^ a8) ^
           (r0 ^ r1 ^ r2 ^ r3 ^ r4 ^ r5 ^ r6 ^ r7 ^ r8) ^
           g_i64_call_sink;
}

#include <stdint.h>

#if defined(__clang__)
#define ESPB_BENCH_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#else
#define ESPB_BENCH_HOT __attribute__((noinline))
#endif

/*
 * Deliberately tiny straight-line I32 leaf. This is the first executable
 * probe for the RISC-V SSA native-register path: two arguments, two
 * definitions, no calls, no loop, and a 32-bit return.
 */
ESPB_BENCH_HOT uint32_t app_main(uint32_t left, uint32_t right)
{
    uint32_t value = right - left;
    value += 7u;
    return value;
}

#include <stdio.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Pure LLVM IR: externalize the hardware counter functions.
 * This prevents the RISC-V CSR inline assembly from being embedded into IR.
 */
#define GENERATE_PURE_IR 1
#ifdef GENERATE_PURE_IR
extern uint32_t esp_cpu_get_cycle_count(void);
extern uint32_t esp_rom_get_cpu_ticks_per_us(void);
#else
#include <esp_cpu.h>
#include <esp_rom_sys.h>
#endif

#define JIT_HOT __attribute__((annotate("espb_jit_hot")))

JIT_HOT
__attribute__((noinline))
uint64_t fibonacci_iterative(int n) {
    if (n <= 1) {
        return n;
    }
    uint64_t a = 0, b = 1;
    for (int i = 2; i <= n; i++) {
        uint64_t temp = a + b;
        a = b;
        b = temp;
    }
    return b;
}

#define PERFORMANCE_TEST_RUNS 7000
#define FIBONACCI_N 85
#define FIBONACCI_N85_EXPECTED 259695496911122585ULL

JIT_HOT
void run_performance_test(void) {
    printf("\n\n=== Performance Benchmark: Fibonacci(%u) ===\n", (uint32_t)FIBONACCI_N);
    printf("Running %u iterations for averaging...\n\n", (uint32_t)PERFORMANCE_TEST_RUNS);

    volatile uint64_t result = 0;
    volatile int n = FIBONACCI_N;

    uint32_t cpu_ticks_per_us = esp_rom_get_cpu_ticks_per_us();
    printf("CPU @ %u MHz\n", cpu_ticks_per_us);

    uint32_t start_cycles = esp_cpu_get_cycle_count();
    for (int i = 0; i < PERFORMANCE_TEST_RUNS; i++) {
        result = fibonacci_iterative(n);
    }
    uint32_t end_cycles = esp_cpu_get_cycle_count();

    uint64_t total_cycles = end_cycles - start_cycles;
    uint64_t avg_cycles = total_cycles / PERFORMANCE_TEST_RUNS;
    uint64_t avg_time_us = avg_cycles / cpu_ticks_per_us;

    printf("Result: %llu (Expected: %llu)\n", (unsigned long long)result, (unsigned long long)FIBONACCI_N85_EXPECTED);
    if (result == FIBONACCI_N85_EXPECTED) {
        printf("Result is CORRECT.\n");
    } else {
        printf("Result is INCORRECT!\n");
    }

    uint64_t total_time_us = total_cycles / cpu_ticks_per_us;
    double total_time_s = (double)total_time_us / 1000000.0;

    printf("Total CPU cycles for %u runs: %llu\n", (uint32_t)PERFORMANCE_TEST_RUNS, (unsigned long long)total_cycles);
    printf("Total execution time: %.2f seconds\n\n", total_time_s);

    printf("Average CPU cycles per call: %llu\n", (unsigned long long)avg_cycles);
    printf("Average time per call: %llu microseconds\n", (unsigned long long)avg_time_us);
    printf("=============================================\n\n");
}

JIT_HOT
void app_main(int32_t arg, const char *text, void *user_data) {
    (void)arg;
    (void)text;
    (void)user_data;
    run_performance_test();
}

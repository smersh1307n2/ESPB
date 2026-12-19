#include <stdio.h>

extern "C" bool espb_jit_bench_run(void)
{
    printf("[ESPB_BENCH] skipped=no_physical_benchmark_artifact\\n");
    return true;
}

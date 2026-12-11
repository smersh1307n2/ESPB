#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "espb_api.h"
#include "espb_interpreter_runtime.h"
#include "espb_jit_precompile.h"
#include "espb_embedded_modules.h"
#include "esp_cpu.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Keep in sync with the private handle layout used by the QEMU test app. */
struct espb_module_handle_t {
    EspbInstance *instance;
    EspbModule *module;
    uint32_t num_func_imports;
};

typedef uint64_t (*NativeBenchFunction)(uint32_t, uint32_t);

extern "C" uint64_t espb_native_bench_arithmetic(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_branches(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_memory(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_calls(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_mul_imm(uint32_t, uint32_t);
extern "C" uint32_t espb_native_bench_ssa_leaf_body(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_fibonacci(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_register_pressure(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_i64_register_pressure(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_i64_call_live_through(uint32_t, uint32_t);

static uint64_t espb_native_bench_ssa_leaf(uint32_t left, uint32_t right)
{
    return (uint64_t)espb_native_bench_ssa_leaf_body(left, right);
}

extern const EspbEmbeddedModule espb_bench_modules[];
extern const size_t espb_bench_module_count;
#if defined(CONFIG_IDF_TARGET_ARCH_XTENSA)
extern "C" {
void espb_i64_probe_window_begin(void);
void espb_i64_probe_window_end(void);
}
#else
static inline void espb_i64_probe_window_begin(void) {}
static inline void espb_i64_probe_window_end(void) {}
#endif

namespace {

constexpr uint32_t kIterations = 1024;
constexpr uint32_t kSeed = 0x13579bdfu;
constexpr size_t kSamples = 7;

struct BenchCase {
    const char *name;
    const char *module_stem;
    NativeBenchFunction native;
};

const BenchCase kCases[] = {
    {"arithmetic", "01_arithmetic", espb_native_bench_arithmetic},
    {"branches", "02_branches", espb_native_bench_branches},
    {"memory", "03_memory", espb_native_bench_memory},
    {"calls", "04_calls", espb_native_bench_calls},
    {"mul_imm", "05_mul_imm", espb_native_bench_mul_imm},
    {"ssa_leaf", "06_ssa_leaf", espb_native_bench_ssa_leaf},
    {"register_pressure", "08_register_pressure", espb_native_bench_register_pressure},
    {"i64_register_pressure", "09_i64_register_pressure", espb_native_bench_i64_register_pressure},
    {"i64_call_live_through", "10_i64_call_live_through", espb_native_bench_i64_call_live_through},
    {"fibonacci", "07_fibonacci", espb_native_bench_fibonacci},
};

uint32_t median_cycles(uint32_t samples[kSamples])
{
    for (size_t i = 1; i < kSamples; ++i) {
        const uint32_t value = samples[i];
        size_t j = i;
        while (j > 0 && samples[j - 1] > value) {
            samples[j] = samples[j - 1];
            --j;
        }
        samples[j] = value;
    }
    return samples[kSamples / 2];
}

const EspbEmbeddedModule *find_module(const char *name)
{
    for (size_t i = 0; i < espb_bench_module_count; ++i) {
        if (strcmp(espb_bench_modules[i].name, name) == 0) {
            return &espb_bench_modules[i];
        }
    }
    return NULL;
}

bool measure_native(const BenchCase &test, uint64_t *result, uint32_t *cycles)
{
    const uint64_t expected = test.native(kIterations, kSeed);
    uint32_t samples[kSamples] = {};

    /* One untimed warm-up before collecting the median. */
    if (test.native(kIterations, kSeed) != expected) {
        return false;
    }
    for (size_t i = 0; i < kSamples; ++i) {
        const uint32_t start = esp_cpu_get_cycle_count();
        const uint64_t actual = test.native(kIterations, kSeed);
        samples[i] = esp_cpu_get_cycle_count() - start;
        if (actual != expected) {
            return false;
        }
    }

    *result = expected;
    *cycles = median_cycles(samples);
    return true;
}

bool measure_espb(const EspbEmbeddedModule &module,
                  bool jit_mode,
                  uint64_t expected,
                  uint64_t *load_us_out,
                  uint64_t *compile_us_out,
                  uint32_t *cycles_out,
                  size_t *jit_bytes_out,
                  uint32_t *heap_before_out,
                  uint32_t *heap_ready_out,
                  uint32_t *heap_after_out)
{
    const uint32_t heap_before = esp_get_free_heap_size();
    const UBaseType_t stack_before = uxTaskGetStackHighWaterMark(NULL);
    const int64_t load_start = esp_timer_get_time();

    espb_handle_t handle = NULL;
    EspbResult status = espb_load_module(module.data, module.size, &handle);
    const uint64_t load_us = (uint64_t)(esp_timer_get_time() - load_start);
    if (status != ESPB_OK) {
        printf("[ESPB_BENCH] load_failed module=%s error=%d\n", module.name, (int)status);
        return false;
    }

    uint64_t compile_us = 0;
    if (jit_mode) {
        const int64_t compile_start = esp_timer_get_time();
        status = espb_jit_precompile_hot_functions(handle->instance, NULL);
        compile_us = (uint64_t)(esp_timer_get_time() - compile_start);
        if (status != ESPB_OK) {
            printf("[ESPB_BENCH] compile_failed module=%s error=%d\n", module.name, (int)status);
            espb_unload_module(handle);
            return false;
        }
    }

    uint32_t hot_count = 0;
    uint32_t compiled_count = 0;
    size_t jit_bytes = 0;
    for (uint32_t i = 0; i < handle->module->num_functions; ++i) {
        EspbFunctionBody *body = &handle->module->function_bodies[i];
        if (body->header.flags & ESPB_FUNC_FLAG_HOT) {
            ++hot_count;
            if (body->is_jit_compiled && body->jit_code) {
                ++compiled_count;
                jit_bytes += body->jit_code_size;
            }
        }
    }

    if ((jit_mode && (hot_count == 0 || compiled_count != hot_count || jit_bytes == 0)) ||
        (!jit_mode && (hot_count != 0 || compiled_count != 0))) {
        printf("[ESPB_BENCH] mode_mismatch module=%s hot=%u compiled=%u bytes=%u\n",
               module.name, (unsigned)hot_count, (unsigned)compiled_count, (unsigned)jit_bytes);
        espb_unload_module(handle);
        return false;
    }

    const uint32_t heap_ready = esp_get_free_heap_size();
    Value args[] = { ESPB_U32(kIterations), ESPB_U32(kSeed) };
    Value output = {};
    const bool probe_window =
        strstr(module.name, "07_fibonacci") != NULL ||
        strstr(module.name, "10_i64_call") != NULL;
    if (probe_window) espb_i64_probe_window_begin();
    status = espb_call_function_sync(handle, "app_main", args, 2, &output);
    if (probe_window) espb_i64_probe_window_end();
    if (status != ESPB_OK || V_U64(output) != expected) {
        printf("[ESPB_BENCH] warmup_mismatch module=%s status=%d actual=0x%016llx expected=0x%016llx\n",
               module.name, (int)status, (unsigned long long)V_U64(output),
               (unsigned long long)expected);
        espb_unload_module(handle);
        return false;
    }

    uint32_t samples[kSamples] = {};
    for (size_t i = 0; i < kSamples; ++i) {
        output = {};
        const uint32_t start = esp_cpu_get_cycle_count();
        status = espb_call_function_sync(handle, "app_main", args, 2, &output);
        samples[i] = esp_cpu_get_cycle_count() - start;
        if (status != ESPB_OK || V_U64(output) != expected) {
            printf("[ESPB_BENCH] result_mismatch module=%s sample=%u status=%d actual=0x%016llx expected=0x%016llx\n",
                   module.name, (unsigned)i, (int)status,
                   (unsigned long long)V_U64(output), (unsigned long long)expected);
            espb_unload_module(handle);
            return false;
        }
    }

    const uint32_t heap_after_exec = esp_get_free_heap_size();
    const UBaseType_t stack_after = uxTaskGetStackHighWaterMark(NULL);
    const uint32_t stack_delta = stack_before > stack_after
        ? (uint32_t)(stack_before - stack_after) : 0u;

    espb_unload_module(handle);
    const uint32_t heap_after = esp_get_free_heap_size();

    *load_us_out = load_us;
    *compile_us_out = compile_us;
    *cycles_out = median_cycles(samples);
    *jit_bytes_out = jit_bytes;
    *heap_before_out = heap_before;
    *heap_ready_out = heap_ready;
    *heap_after_out = heap_after;

    printf("[ESPB_BENCH_MEM] module=%s heap_before=%u heap_ready=%u heap_after_exec=%u heap_after_unload=%u stack_peak_delta_words=%u\n",
           module.name, (unsigned)heap_before, (unsigned)heap_ready,
           (unsigned)heap_after_exec, (unsigned)heap_after, (unsigned)stack_delta);
    return true;
}

} // namespace

extern "C" bool espb_jit_bench_run(void)
{
    if (espb_bench_module_count == 0) {
        printf("[ESPB_BENCH] skipped=no_benchmark_modules\n");
        return true;
    }

    const size_t expected_modules = 2u * (sizeof(kCases) / sizeof(kCases[0]));
    if (espb_bench_module_count != expected_modules) {
        printf("[ESPB_BENCH] module_count_mismatch actual=%u expected=%u\\n",
               (unsigned)espb_bench_module_count, (unsigned)expected_modules);
        return false;
    }

    printf("[ESPB_BENCH] suite_begin cases=%u iterations=%u samples=%u\n",
           (unsigned)(sizeof(kCases) / sizeof(kCases[0])),
           (unsigned)kIterations, (unsigned)kSamples);

    bool all_passed = true;
    uint32_t passed = 0;
    for (const BenchCase &test : kCases) {
        char interpreter_name[80];
        char jit_name[80];
        snprintf(interpreter_name, sizeof(interpreter_name),
                 "bench_interp__%s.espb", test.module_stem);
        snprintf(jit_name, sizeof(jit_name),
                 "bench_jit__%s.espb", test.module_stem);

        const EspbEmbeddedModule *interpreter = find_module(interpreter_name);
        const EspbEmbeddedModule *jit = find_module(jit_name);
        if (!interpreter || !jit) {
            printf("[ESPB_BENCH] missing_pair case=%s interpreter=%s jit=%s\n",
                   test.name, interpreter ? "yes" : "no", jit ? "yes" : "no");
            all_passed = false;
            continue;
        }

        uint64_t native_result = 0;
        uint32_t native_cycles = 0;
        if (!measure_native(test, &native_result, &native_cycles)) {
            printf("[ESPB_BENCH] native_failed case=%s\n", test.name);
            all_passed = false;
            continue;
        }

        uint64_t interpreter_load_us = 0, interpreter_compile_us = 0;
        uint64_t jit_load_us = 0, jit_compile_us = 0;
        uint32_t interpreter_cycles = 0, jit_cycles = 0;
        size_t interpreter_jit_bytes = 0, jit_bytes = 0;
        uint32_t interpreter_heap_before = 0, interpreter_heap_ready = 0, interpreter_heap_after = 0;
        uint32_t jit_heap_before = 0, jit_heap_ready = 0, jit_heap_after = 0;

        const bool interpreter_ok = measure_espb(
            *interpreter, false, native_result,
            &interpreter_load_us, &interpreter_compile_us,
            &interpreter_cycles, &interpreter_jit_bytes,
            &interpreter_heap_before, &interpreter_heap_ready, &interpreter_heap_after);
        const bool jit_ok = measure_espb(
            *jit, true, native_result,
            &jit_load_us, &jit_compile_us,
            &jit_cycles, &jit_bytes,
            &jit_heap_before, &jit_heap_ready, &jit_heap_after);

        if (!interpreter_ok || !jit_ok) {
            printf("[ESPB_BENCH] case=%s result=FAIL native=0x%016llx\n",
                   test.name, (unsigned long long)native_result);
            all_passed = false;
            continue;
        }

        printf("[ESPB_BENCH] case=%s result=PASS value=0x%016llx native_cycles=%u interpreter_cycles=%u jit_cycles=%u native_cpi=%u interpreter_cpi=%u jit_cpi=%u interpreter_load_us=%llu jit_load_us=%llu jit_compile_us=%llu jit_code_bytes=%u interpreter_heap_delta=%ld jit_heap_delta=%ld\n",
               test.name, (unsigned long long)native_result,
               (unsigned)native_cycles, (unsigned)interpreter_cycles, (unsigned)jit_cycles,
               (unsigned)(native_cycles / kIterations),
               (unsigned)(interpreter_cycles / kIterations),
               (unsigned)(jit_cycles / kIterations),
               (unsigned long long)interpreter_load_us,
               (unsigned long long)jit_load_us,
               (unsigned long long)jit_compile_us,
               (unsigned)jit_bytes,
               (long)((int64_t)interpreter_heap_before - (int64_t)interpreter_heap_after),
               (long)((int64_t)jit_heap_before - (int64_t)jit_heap_after));
        ++passed;
    }

    const size_t expected_cases = sizeof(kCases) / sizeof(kCases[0]);
    printf("[ESPB_BENCH] suite=%s passed=%u expected=%u\n",
           (all_passed && passed == expected_cases) ? "PASS" : "FAIL",
           (unsigned)passed, (unsigned)expected_cases);
    return all_passed && passed == expected_cases;
}

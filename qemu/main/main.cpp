#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "espb_api.h"
#include "espb_interpreter_runtime.h"
#include "espb_jit_precompile.h"
#include "espb_embedded_modules.h"
#include "esp_system.h"
#include "esp_cpu.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "espb_host_symbols.h"
#include "espb_fast_symbols.h"
#include "espb_callback_system.h"
#include <stdlib.h>

// The opaque public handle is intentionally opened only in this QEMU test
// translation unit. Keep this layout in sync with espb_api.c; production API
// users continue to see an opaque handle.
struct espb_module_handle_t {
    EspbInstance *instance;
    EspbModule *module;
    uint32_t num_func_imports;
};

typedef void (*qemu_cb1_t)(void *);
typedef void (*qemu_cb2_t)(int, void *);

__attribute__((noinline, optimize("O0")))
void host_invoke_cb(qemu_cb1_t cb, void *user_data)
{
    if (cb) cb(user_data);
}

__attribute__((noinline, optimize("O0")))
void host_invoke_cb2(qemu_cb2_t cb, int value, void *user_data)
{
    if (cb) cb(value, user_data);
}

void my_custom_print(const char *message)
{
    printf("QEMU custom print: %s\n", message ? message : "(null)");
}

void native_set_magic_number(int *out_value)
{
    if (out_value) *out_value = 42;
}

/*
 * RV32 ESP-Clang emits one 64-bit atomic exchange helper import in the
 * targeted atomics probe. QEMU runs this deterministic single-threaded
 * semantic case; this helper provides the expected sequential exchange
 * semantics without changing firmware/toolchain atomics or production code.
 * This wrapper is intentionally QEMU-test-only and single-threaded.
 */
uint64_t qemu_atomic_exchange_8(volatile void *address,
                                uint64_t value,
                                int memory_order)
{
    (void)memory_order;
    volatile uint64_t *target = (volatile uint64_t *)address;
    const uint64_t previous = *target;
    *target = value;
    return previous;
}

/* QEMU-only 32-bit atomic shims for the all_tests semantic corpus. The
 * corpus executes these operations serially, so volatile loads/stores are
 * sufficient here and avoid target-specific libatomic dependencies. */
static uint32_t qemu_atomic_fetch_add_4(volatile void *address, uint32_t value, int memory_order)
{
    (void)memory_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    const uint32_t previous = *target;
    *target = previous + value;
    return previous;
}

static uint32_t qemu_atomic_exchange_4(volatile void *address, uint32_t value, int memory_order)
{
    (void)memory_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    const uint32_t previous = *target;
    *target = value;
    return previous;
}

static bool qemu_atomic_compare_exchange_4(volatile void *address, void *expected,
                                           uint32_t desired, bool weak,
                                           int success_order, int failure_order)
{
    (void)weak; (void)success_order; (void)failure_order;
    volatile uint32_t *target = (volatile uint32_t *)address;
    uint32_t *expected_value = (uint32_t *)expected;
    const uint32_t previous = *target;
    if (previous == *expected_value) {
        *target = desired;
        return true;
    }
    *expected_value = previous;
    return false;
}

// The checked-in timer test module can carry a millisecond-to-tick zero
// period from an earlier translation. Keep QEMU progressing and report the
// shim explicitly; FreeRTOS requires a positive tick period.
static TimerHandle_t qemu_xTimerCreate(const char *name,
                                       TickType_t period,
                                       UBaseType_t auto_reload,
                                       void *timer_id,
                                       TimerCallbackFunction_t callback)
{
    if (period == 0) {
        printf("[ESPB_RTOS] timer_period_clamped_from_zero name=%s\n",
               name ? name : "(null)");
        period = 1;
    }
    return xTimerCreate(name, period, auto_reload, timer_id, callback);
}

static const EspbSymbolFast qemu_fast_symbols[] = {
#include "symbols/custom_fast.sym"
};

static const EspbSymbol qemu_named_symbols[] = {
    {"printf", (const void*)&printf},
    {"puts", (const void*)&puts},
    {"putchar", (const void*)&putchar},
    {"fabsf", (const void*)&fabsf}, {"sqrtf", (const void*)&sqrtf},
    {"fminf", (const void*)&fminf}, {"fmaxf", (const void*)&fmaxf},
    {"fabs", (const void*)static_cast<double (*)(double)>(&::fabs)},
    {"sqrt", (const void*)static_cast<double (*)(double)>(&::sqrt)},
    {"fmin", (const void*)static_cast<double (*)(double, double)>(&::fmin)},
    {"fmax", (const void*)static_cast<double (*)(double, double)>(&::fmax)},
    {"strcpy", (const void*)&strcpy}, {"strcmp", (const void*)&strcmp},
    {"memcpy", (const void*)&memcpy}, {"memcmp", (const void*)&memcmp},
    {"memset", (const void*)&memset},
    {"esp_rom_get_cpu_ticks_per_us", (const void*)&esp_rom_get_cpu_ticks_per_us},
    {"esp_cpu_get_cycle_count", (const void*)&esp_cpu_get_cycle_count},
    {"__atomic_fetch_add_4", (const void*)&qemu_atomic_fetch_add_4},
    {"__atomic_exchange_4", (const void*)&qemu_atomic_exchange_4},
    {"__atomic_compare_exchange_4", (const void*)&qemu_atomic_compare_exchange_4},
    {"host_invoke_cb", (const void*)&host_invoke_cb},
    {"host_invoke_cb2", (const void*)&host_invoke_cb2},
    {"__atomic_exchange_8", (const void*)&qemu_atomic_exchange_8},
    // These modules use the regular named-import path (not IDF fast indices).
    {"vTaskDelay", (const void*)&vTaskDelay},
    {"xTaskCreatePinnedToCore", (const void*)&xTaskCreatePinnedToCore},
    {"vTaskDelete", (const void*)&vTaskDelete},
    {"xTaskGetTickCount", (const void*)&xTaskGetTickCount},
    {"xTimerCreate", (const void*)&qemu_xTimerCreate},
    {"xTimerGenericCommand", (const void*)&xTimerGenericCommand},
    {"pvTimerGetTimerID", (const void*)&pvTimerGetTimerID},
    ESP_ELFSYM_END
};

static int32_t qemu_native_switch_probe(int32_t value)
{
    if (value < 0) return -1;
    if (value == 0) return 7;
    switch (value) {
        case 1: return 11;
        case 2: return 13;
        case 3: return 17;
        default: return 19;
    }
}

static uint64_t qemu_native_conversion_probe(int64_t wide, int32_t narrow)
{
    const uint8_t u8 = (uint8_t)narrow;
    const int8_t s8 = (int8_t)narrow;
    const uint16_t u16 = (uint16_t)narrow;
    const int16_t s16 = (int16_t)narrow;
    const int32_t truncated = (int32_t)wide;
    const uint32_t truncated_unsigned = (uint32_t)wide;
    const int64_t sign_extended = (int64_t)narrow;
    const uint64_t zero_extended = (uint64_t)(uint32_t)narrow;

    uint64_t mix = (uint64_t)u8;
    mix ^= (uint64_t)(int64_t)s8 << 8;
    mix ^= (uint64_t)u16 << 16;
    mix ^= (uint64_t)(int64_t)s16 << 32;
    mix ^= (uint32_t)truncated;
    mix ^= (uint64_t)truncated_unsigned << 1;
    mix ^= (uint64_t)sign_extended;
    mix ^= zero_extended << 2;
    return mix;
}

static int32_t qemu_native_atomic_i32_probe(void)
{
    volatile int32_t value = 10;
    const int32_t old_add = __atomic_fetch_add(&value, 5, __ATOMIC_SEQ_CST);
    const int32_t old_sub = __atomic_fetch_sub(&value, 3, __ATOMIC_SEQ_CST);
    const int32_t old_and = __atomic_fetch_and(&value, 0x0f, __ATOMIC_SEQ_CST);
    const int32_t old_or = __atomic_fetch_or(&value, 0x20, __ATOMIC_SEQ_CST);
    const int32_t old_xor = __atomic_fetch_xor(&value, 0x03, __ATOMIC_SEQ_CST);
    const int32_t old_exchange = __atomic_exchange_n(&value, 42, __ATOMIC_SEQ_CST);
    int32_t expected = 42;
    const int success = __atomic_compare_exchange_n(
        &value, &expected, 100, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    expected = 99;
    const int failure = __atomic_compare_exchange_n(
        &value, &expected, 200, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    const int32_t loaded = __atomic_load_n(&value, __ATOMIC_SEQ_CST);
    __atomic_store_n(&value, 77, __ATOMIC_SEQ_CST);
    const int32_t stored = __atomic_load_n(&value, __ATOMIC_SEQ_CST);

    return old_add + old_sub + old_and + old_or + old_xor +
           old_exchange + success + failure + loaded + stored;
}

extern "C" bool espb_jit_bench_run(void);

/* The per-module heap-leak invariant (unload must restore the pre-load heap)
 * counts process-global library caches against whichever module window first
 * triggers their lazy initialization. The esp_heap_trace runs (a00b112 and
 * 4b28645, STACK_DEPTH 2/4) showed the surviving allocations are newlib mprec
 * workspace: _Balloc Bigint freelist blocks (20 + 8*k bytes, k = 1, 2, 4, 8,
 * 16 words) and _dtoa_r valloc buffers, allocated by the first float
 * formatting/strtod of a new precision class, plus the espb_callback_system
 * mutex created during the first module load. Those caches are kept forever
 * for reuse by design, so warm them up before any traced module window
 * instead of letting the first float-printing module pay the cost. */
static void qemu_warmup_process_caches(void)
{
    /* espb_callback_system_init() is idempotent; initialize the shared
     * callback mutex here instead of inside the first module window. */
    (void)espb_callback_system_init();

    /* Saturate newlib's cached dtoa/strtod workspace: sweep a grid of
     * exponents and precisions until a full round no longer allocates, so
     * every precision class any module might print is already cached. */
    char buf[512];
    uint32_t prev_free = esp_get_free_heap_size();
    for (int round = 0; round < 16; ++round) {
        for (int e = -45; e <= 45; ++e) {
            const double v = 1.2345678901234567 * pow(10.0, e);
            snprintf(buf, sizeof(buf), "%f|%e|%g|%.17e|%.17g|%.*f|%.*e",
                     v, v, v, v, v, round + 1, v, round + 1, v);
            const double back = strtod(buf, NULL);
            snprintf(buf, sizeof(buf), "%.17e|%f|%g", back, back, back);
        }
        const uint32_t now_free = esp_get_free_heap_size();
        printf("[ESPB_WARMUP] float_caches round=%d free=%u delta=%d\n",
               round, (unsigned)now_free,
               (int)((int64_t)now_free - (int64_t)prev_free));
        if (now_free == prev_free) {
            break;
        }
        prev_free = now_free;
    }

    /* Subnormal classes need their own Bigint sizes; cover the far tail so
     * even a stray low-level diagnostic that prints raw bits as f64 cannot
     * grow the mprec caches inside a traced window. */
    static const double tiny_values[] = {
        4.9406564584124654e-324, 2.2250738585072014e-308, 1.0e-310, 1.0e-320,
    };
    for (unsigned i = 0; i < sizeof(tiny_values) / sizeof(tiny_values[0]); ++i) {
        snprintf(buf, sizeof(buf), "%f|%e|%g|%.17e|%.*f",
                 tiny_values[i], tiny_values[i], tiny_values[i], tiny_values[i], 17,
                 tiny_values[i]);
        snprintf(buf, sizeof(buf), "%.17e|%f", strtod(buf, NULL), strtod(buf, NULL));
        (void)strtod(buf, NULL);
    }
}

extern "C" void app_main(void)
{
    printf("--- ESPB dual-mode QEMU tests ---\n");
    espb_register_custom_index_symbol_table(qemu_fast_symbols);
    espb_register_symbol_table(0, qemu_named_symbols);

    printf("[ESPB_NATIVE] switch2=%ld switchneg=%ld switchdefault=%ld\n",
           (long)qemu_native_switch_probe(2),
           (long)qemu_native_switch_probe(-1),
           (long)qemu_native_switch_probe(99));
    printf("[ESPB_NATIVE] conversion=0x%016llx expected=0xffffcdedf8dbbd27\n",
           (unsigned long long)qemu_native_conversion_probe(
               0x123456789ll, (int32_t)0x89abcdefu));
    printf("[ESPB_NATIVE] atomic_i32=%ld expected=318\n",
           (long)qemu_native_atomic_i32_probe());

    /* Paired native/Interpreter/JIT microbenchmarks run before the regular corpus. */
    if (!espb_jit_bench_run()) {
        printf("--- ESPB JIT benchmark suite failed ---\n");
        return;
    }

    char qemu_message[] = "Hello from ESPB_WORK QEMU";
    Value args[] = {
        ESPB_I32(1112),
        ESPB_PTR(qemu_message),
        ESPB_PTR(NULL)
    };

    printf("[ESPB_TEST] module_count=%u\n", (unsigned)espb_embedded_module_count);

    qemu_warmup_process_caches();

    size_t first_jit_index = espb_embedded_module_count;
    size_t jit_atomics_index = espb_embedded_module_count;
    for (size_t i = 0; i < espb_embedded_module_count; ++i) {
        if (strncmp(espb_embedded_modules[i].name, "jit__", 5) == 0 &&
            first_jit_index == espb_embedded_module_count) {
            first_jit_index = i;
        }
        if (strcmp(espb_embedded_modules[i].name, "jit__08_atomics.espb") == 0) {
            jit_atomics_index = i;
        }
    }

    for (size_t execution_index = 0; execution_index < espb_embedded_module_count; ++execution_index) {
        size_t module_index = execution_index;
        if (jit_atomics_index < espb_embedded_module_count &&
            first_jit_index < jit_atomics_index) {
            if (execution_index == first_jit_index) {
                module_index = jit_atomics_index;
            } else if (execution_index > first_jit_index &&
                       execution_index <= jit_atomics_index) {
                module_index = execution_index - 1;
            }
        }
        const EspbEmbeddedModule &module = espb_embedded_modules[module_index];
        const bool jit_mode = strncmp(module.name, "jit__", 5) == 0;
        printf("[ESPB_TEST] module=%s size=%u\n", module.name, (unsigned)module.size);
        const int64_t module_start_us = esp_timer_get_time();
        int64_t load_us = 0;
        int64_t first_call_us = 0;
        int64_t jit_compile_us = 0;
        int64_t jit_exec_us = 0;
        int64_t unload_us = 0;

        const uint32_t heap_before_load = esp_get_free_heap_size();
        const uint32_t min_heap_before = esp_get_minimum_free_heap_size();
        const UBaseType_t stack_hwm_before = uxTaskGetStackHighWaterMark(NULL);

        espb_handle_t handle = NULL;
        const int64_t load_start_us = esp_timer_get_time();
        EspbResult result = espb_load_module(module.data, module.size, &handle);
        if (result != ESPB_OK) {
            printf("[ESPB_TEST] load_failed=%s error=%d\n", module.name, (int)result);
            return;
        }
        load_us = esp_timer_get_time() - load_start_us;
        const uint32_t heap_after_load = esp_get_free_heap_size();

        if (jit_mode) {
            const int64_t jit_compile_start_us = esp_timer_get_time();
            result = espb_jit_precompile_selected_functions(handle->instance, NULL);
            if (result != ESPB_OK) {
                printf("[ESPB_TEST] precompile_partial=%s error=%d\n", module.name, (int)result);
            }
            jit_compile_us = esp_timer_get_time() - jit_compile_start_us;
        }

        const bool is_one_shot_test_group = strstr(module.name, "13_all_tests") != NULL;
        if (jit_mode && is_one_shot_test_group) {
            /* This group mutates its table and starts RTOS callbacks; do not
             * run app_main twice on the same instance for a JIT warmup. */
            printf("[ESPB_TEST] warmup_skipped=%s reason=stateful_test_group\n", module.name);
        } else {
            const int64_t first_call_start_us = esp_timer_get_time();
            result = espb_call_function_sync(handle, "app_main", args, 3, NULL);
            if (result != ESPB_OK) {
                printf("[ESPB_TEST] warmup_failed=%s error=%d\n", module.name, (int)result);
                espb_unload_module(handle);
                return;
            }
            first_call_us = esp_timer_get_time() - first_call_start_us;
        }

        // Repeat the historical Fibonacci interpreter benchmark so QEMU timing
        // spread can be evaluated from a sample set rather than one invocation.
        // Keep this benchmark out of the HOT/JIT path.
        if (!jit_mode && strcmp(module.name, "interp__12_fibonacci_historical.espb") == 0) {
            enum { QEMU_INTERP_REPEAT_SAMPLES = 7 };
            for (uint32_t sample = 0; sample < QEMU_INTERP_REPEAT_SAMPLES; ++sample) {
                printf("[ESPB_INTERP_REPEAT] begin module=%s sample=%u\n",
                       module.name, (unsigned)sample);
                const int64_t repeat_start_us = esp_timer_get_time();
                result = espb_call_function_sync(handle, "app_main", args, 3, NULL);
                const int64_t repeat_elapsed_us = esp_timer_get_time() - repeat_start_us;
                if (result != ESPB_OK) {
                    printf("[ESPB_TEST] interpreter_repeat_failed=%s sample=%u error=%d\n",
                           module.name, (unsigned)sample, (int)result);
                    espb_unload_module(handle);
                    return;
                }
                printf("[ESPB_INTERP_REPEAT] end module=%s sample=%u elapsed_us=%lld\n",
                       module.name, (unsigned)sample, (long long)repeat_elapsed_us);
            }
        }

        uint32_t hot_count = 0;
        uint32_t compiled_hot_count = 0;
        size_t jit_code_bytes = 0;
        for (uint32_t i = 0; i < handle->module->num_functions; ++i) {
            EspbFunctionBody *body = &handle->module->function_bodies[i];
            const uint16_t declared_regs = body->header.num_virtual_regs;
            const uint16_t max_used_regs = (uint16_t)body->header.max_reg_used + 1u;
            printf("[ESPB_FRAME] module=%s function=%u vregs=%u max_reg_used=%u max_used_regs=%u frame_size=%u\n",
                   module.name, (unsigned)i, (unsigned)declared_regs,
                   (unsigned)body->header.max_reg_used, (unsigned)max_used_regs,
                   (unsigned)body->header.frame_size);
            if (body->header.flags & ESPB_FUNC_FLAG_HOT) {
                ++hot_count;
                if (body->is_jit_compiled && body->jit_code) {
                    ++compiled_hot_count;
                    jit_code_bytes += body->jit_code_size;
                }
            }
        }

        if (jit_mode) {
            if (hot_count == 0 || compiled_hot_count != hot_count) {
                printf("[ESPB_TEST] jit_not_ready=%s hot=%u compiled=%u\n",
                       module.name, (unsigned)hot_count, (unsigned)compiled_hot_count);
                espb_unload_module(handle);
                return;
            }
            printf("[ESPB_TEST] jit_ready=%s hot=%u compiled=%u jit_bytes=%u\n",
                   module.name, (unsigned)hot_count, (unsigned)compiled_hot_count,
                   (unsigned)jit_code_bytes);
        } else {
            if (hot_count != 0 || compiled_hot_count != 0) {
                printf("[ESPB_TEST] interpreter_not_clean=%s hot=%u compiled=%u\n",
                       module.name, (unsigned)hot_count, (unsigned)compiled_hot_count);
                espb_unload_module(handle);
                return;
            }
            printf("[ESPB_TEST] interp_ready=%s hot=0 compiled=0\n", module.name);
        }

        const uint32_t heap_after_ready = esp_get_free_heap_size();
        const bool is_bounded_rtos =
            strstr(module.name, "09_freertos_task") != NULL ||
            strstr(module.name, "10_freertos_timer") != NULL;

        if (jit_mode) {
            const int64_t jit_exec_start_us = esp_timer_get_time();
            result = espb_call_function_sync(handle, "app_main", args, 3, NULL);
            if (result != ESPB_OK) {
                printf("[ESPB_TEST] call_failed=%s error=%d\n", module.name, (int)result);
                espb_unload_module(handle);
                return;
            }
            jit_exec_us = esp_timer_get_time() - jit_exec_start_us;
        }

        if (is_bounded_rtos) {
            vTaskDelay(pdMS_TO_TICKS(20));
            printf("[ESPB_TEST] bounded_rtos_calls=%s count=1\n", module.name);
        }

        const uint32_t heap_after_exec = esp_get_free_heap_size();
        const uint32_t min_heap_after = esp_get_minimum_free_heap_size();
        const UBaseType_t stack_hwm_after = uxTaskGetStackHighWaterMark(NULL);

        const int64_t unload_start_us = esp_timer_get_time();
        espb_unload_module(handle);
        unload_us = esp_timer_get_time() - unload_start_us;
        const uint32_t heap_after_unload = esp_get_free_heap_size();
        const UBaseType_t stack_hwm_delta =
            stack_hwm_before > stack_hwm_after ? stack_hwm_before - stack_hwm_after : 0;
        printf("[ESPB_MEM] module=%s heap_before=%u heap_loaded=%u heap_ready=%u heap_after_exec=%u heap_after_unload=%u min_heap_before=%u min_heap_after=%u stack_hwm_before_words=%u stack_hwm_after_words=%u stack_hwm_peak_delta_words=%u\n",
               module.name, (unsigned)heap_before_load, (unsigned)heap_after_load,
               (unsigned)heap_after_ready, (unsigned)heap_after_exec,
               (unsigned)heap_after_unload, (unsigned)min_heap_before,
               (unsigned)min_heap_after, (unsigned)stack_hwm_before,
               (unsigned)stack_hwm_after, (unsigned)stack_hwm_delta);
        printf("[ESPB_TEST] module_done=%s mode=%s\n", module.name, jit_mode ? "jit" : "interpreter");
        printf("[ESPB_TIME] module=%s mode=%s load_us=%lld first_call_us=%lld jit_compile_us=%lld jit_exec_us=%lld unload_us=%lld total_us=%lld\n",
               module.name, jit_mode ? "jit" : "interpreter",
               (long long)load_us, (long long)first_call_us,
               (long long)jit_compile_us, (long long)jit_exec_us,
               (long long)unload_us,
               (long long)(esp_timer_get_time() - module_start_us));
    }

    printf("--- ESPB dual-mode QEMU tests finished ---\n");
}

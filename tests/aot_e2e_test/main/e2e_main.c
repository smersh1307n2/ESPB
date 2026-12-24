/*
 * End-to-end AOT on-device vertical slice test (QEMU / hardware):
 *   - Storage-agnostic EspbAotModuleSource:
 *       * POSIX VFS file source (tested here on SPIFFS; same adapter works on LittleFS/FATFS/SD)
 *       * Memory buffer source
 *       * Custom callback source (probe/acquire/release lifecycle check)
 *   - Boot 1: clean store + write .espb to VFS, compile & execute via XIP, reboot (esp_restart).
 *   - Boot 2:
 *       * XIP reuse across reboot (ESPB_AOT_EXEC_XIP_REUSED, zero JIT compile)
 *       * Version upgrade v1 -> v2 auto-recompile & A/B replacement
 *       * Same-version source_crc32 change auto-recompile
 *       * Flash AOT corruption / ABI invalidation self-heal
 *       * Fallback paths: ESPB_AOT_EXEC_JIT_FALLBACK & ESPB_AOT_EXEC_INTERP_FALLBACK
 *       * Custom callback release + heap integrity check
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "espb_aot.h"
#include "espb_api.h"
#include "espb_callback_system.h"
#include "espb_host_symbols.h"
#include "espb_manager.h"
#include "espb_contract_host.h"

extern void iram_pool_init_wrapper(void);

/* FreeRTOS timer start/stop/delete are macros, so expose callable adapters
 * under the import names used by the paired 13_all_tests module. */
static BaseType_t aot_import_xTimerStart(TimerHandle_t timer, TickType_t wait_ticks) {
    return xTimerStart(timer, wait_ticks);
}
static BaseType_t aot_import_xTimerStop(TimerHandle_t timer, TickType_t wait_ticks) {
    return xTimerStop(timer, wait_ticks);
}
static BaseType_t aot_import_xTimerDelete(TimerHandle_t timer, TickType_t wait_ticks) {
    return xTimerDelete(timer, wait_ticks);
}

static void aot_import_host_invoke_cb(void (*cb)(void *), void *user_data) {
    if (cb) cb(user_data);
}
static void aot_import_host_invoke_cb2(void (*cb)(int, void *), int value, void *user_data) {
    if (cb) cb(value, user_data);
}

/* The wasm test module imports GCC atomic helper names. Use one port critical
 * section so the test has the same sequentially-consistent behavior on both
 * Xtensa and RISC-V, including 64-bit operations. */
static portMUX_TYPE s_aot_atomic_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t aot_import_atomic_fetch_add_4(volatile void *ptr, uint32_t value, int order) {
    (void)order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    uint32_t old = *(volatile uint32_t *)ptr;
    *(volatile uint32_t *)ptr = old + value;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
    return old;
}
static uint32_t aot_import_atomic_exchange_4(volatile void *ptr, uint32_t value, int order) {
    (void)order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    uint32_t old = *(volatile uint32_t *)ptr;
    *(volatile uint32_t *)ptr = value;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
    return old;
}
static bool aot_import_atomic_compare_exchange_4(volatile void *ptr, void *expected,
                                                  uint32_t desired, bool weak,
                                                  int success_order, int failure_order) {
    (void)weak; (void)success_order; (void)failure_order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    uint32_t old = *(volatile uint32_t *)ptr;
    bool ok = old == *(uint32_t *)expected;
    if (ok) *(volatile uint32_t *)ptr = desired;
    else *(uint32_t *)expected = old;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
    return ok;
}
static uint64_t aot_import_atomic_fetch_sub_8(volatile void *ptr, uint64_t value, int order) {
    (void)order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    uint64_t old = *(volatile uint64_t *)ptr;
    *(volatile uint64_t *)ptr = old - value;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
    return old;
}
static void aot_import_atomic_store_8(volatile void *ptr, uint64_t value, int order) {
    (void)order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    *(volatile uint64_t *)ptr = value;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
}
static uint64_t aot_import_atomic_load_8(volatile void *ptr, int order) {
    (void)order;
    portENTER_CRITICAL(&s_aot_atomic_mux);
    uint64_t value = *(volatile uint64_t *)ptr;
    portEXIT_CRITICAL(&s_aot_atomic_mux);
    return value;
}

extern const uint8_t fib_espb_start[] asm("_binary_11_fibonacci_jit_espb_start");
extern const uint8_t fib_espb_end[] asm("_binary_11_fibonacci_jit_espb_end");
extern const uint8_t calls_espb_start[] asm("_binary_test_04_calls_calls_espb_start");
extern const uint8_t calls_espb_end[] asm("_binary_test_04_calls_calls_espb_end");
extern const uint8_t all_tests_espb_start[] asm("_binary_13_all_tests_jit_espb_start");
extern const uint8_t all_tests_espb_end[] asm("_binary_13_all_tests_jit_espb_end");
extern const uint8_t contract_provider_espb_start[] asm("_binary_contract_provider_jit_espb_start");
extern const uint8_t contract_provider_espb_end[] asm("_binary_contract_provider_jit_espb_end");
extern const uint8_t contract_consumer_espb_start[] asm("_binary_contract_consumer_jit_espb_start");
extern const uint8_t contract_consumer_espb_end[] asm("_binary_contract_consumer_jit_espb_end");

#define AOT_E2E_BOOT_MAGIC    0xA07E2E03u
#define AOT_E2E_MOD_ID_FIB    0x1100F1B0u
#define AOT_E2E_MOD_ID_CALL   0x0400CA11u
#define AOT_E2E_MOD_ID_ALL    0x1300A117u
#define AOT_E2E_MOD_ID_CUSTOM 0x0400C057u
#define AOT_E2E_MOD_ID_UNCACH 0x99000001u
#define AOT_E2E_VFS_BASE      "/modules"
#define AOT_E2E_FIB_VFS_PATH  "/modules/fib.espb"

RTC_NOINIT_ATTR static uint32_t s_boot_magic;
RTC_NOINIT_ATTR static uint32_t s_boot_stage;

static const EspbSymbol s_test_named_symbols[] = {
    {"printf", (const void *)&printf},
    {"puts", (const void *)&puts},
    {"putchar", (const void *)&putchar},
    {"strcmp", (const void *)&strcmp},
    {"strcpy", (const void *)&strcpy},
    {"memcmp", (const void *)&memcmp},
    {"memcpy", (const void *)&memcpy},
    {"memset", (const void *)&memset},
    {"malloc", (const void *)&malloc},
    {"free", (const void *)&free},
    {"sqrtf", (const void *)&sqrtf},
    {"sqrt", (const void *)&sqrt},
    {"fabsf", (const void *)&fabsf},
    {"fabs", (const void *)&fabs},
    {"host_invoke_cb", (const void *)&aot_import_host_invoke_cb},
    {"host_invoke_cb2", (const void *)&aot_import_host_invoke_cb2},
    {"vTaskDelay", (const void *)&vTaskDelay},
    {"vTaskDelete", (const void *)&vTaskDelete},
    {"xTaskCreate", (const void *)&xTaskCreate},
    {"xTaskCreatePinnedToCore", (const void *)&xTaskCreatePinnedToCore},
    {"xTaskGetTickCount", (const void *)&xTaskGetTickCount},
    {"xTimerGenericCommand", (const void *)&xTimerGenericCommand},
    {"xTimerCreate", (const void *)&xTimerCreate},
    {"xTimerStart", (const void *)&aot_import_xTimerStart},
    {"xTimerStop", (const void *)&aot_import_xTimerStop},
    {"xTimerDelete", (const void *)&aot_import_xTimerDelete},
    {"pvTimerGetTimerID", (const void *)&pvTimerGetTimerID},
    {"__atomic_fetch_add_4", (const void *)&aot_import_atomic_fetch_add_4},
    {"__atomic_exchange_4", (const void *)&aot_import_atomic_exchange_4},
    {"__atomic_compare_exchange_4", (const void *)&aot_import_atomic_compare_exchange_4},
    {"__atomic_fetch_sub_8", (const void *)&aot_import_atomic_fetch_sub_8},
    {"__atomic_store_8", (const void *)&aot_import_atomic_store_8},
    {"__atomic_load_8", (const void *)&aot_import_atomic_load_8},
    ESP_ELFSYM_END
};

typedef struct {
    int32_t add_calls;
    int32_t cb_calls;
    int32_t last_cb_val;
} TestContractCtx;

static EspbResult test_contract_add(void *ctx, const Value *args, uint32_t num_args, Value *out_result) {
    TestContractCtx *c = (TestContractCtx *)ctx;
    if (!c || !args || num_args < 2u || !out_result) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    c->add_calls++;
    *out_result = ESPB_I32(args[0].i32 + args[1].i32);
    return ESPB_OK;
}

static EspbResult test_contract_on_event(void *ctx, const Value *args, uint32_t num_args, Value *out_result) {
    (void)out_result;
    TestContractCtx *c = (TestContractCtx *)ctx;
    if (!c) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    c->cb_calls++;
    c->last_cb_val = (args && num_args > 0u) ? args[0].i32 : 0;
    return ESPB_OK;
}

static bool mount_modules_vfs(void) {
    esp_vfs_spiffs_conf_t conf = {
        .base_path = AOT_E2E_VFS_BASE,
        .partition_label = "espb_modules",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        printf("[AOT_E2E] spiffs mount failed: %d\n", (int)err);
        return false;
    }
    return true;
}

static bool write_file_bytes(const char *path, const uint8_t *data, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("[AOT_E2E] fopen wb failed: %s\n", path);
        return false;
    }
    const size_t n = fwrite(data, 1u, size, f);
    fclose(f);
    return (n == size);
}

static bool verify_xip_pointers(const EspbAotRuntimeModule *rt, const char *tag) {
    if (!rt->aot_handle.is_mapped || rt->aot_handle.func_count == 0u) {
        printf("[AOT_E2E] %s not mapped (mapped=%d funcs=%lu)\n",
               tag, (int)rt->aot_handle.is_mapped, (unsigned long)rt->aot_handle.func_count);
        return false;
    }
    const uintptr_t base = (uintptr_t)rt->aot_handle.mapped_base;
    const uintptr_t end = base + rt->aot_handle.mapped_size;
    for (uint32_t i = 0; i < rt->module->num_functions; ++i) {
        const EspbFunctionBody *b = &rt->module->function_bodies[i];
        if (b->is_jit_compiled) {
            const uintptr_t p = (uintptr_t)b->jit_code;
            if (p < base || p >= end || esp_ptr_in_iram(b->jit_code)) {
                printf("[AOT_E2E] %s bad XIP ptr f=%lu p=%p [%p,%p) iram=%d\n",
                       tag, (unsigned long)i, b->jit_code,
                       (void *)base, (void *)end, (int)esp_ptr_in_iram(b->jit_code));
                return false;
            }
        }
    }
    return true;
}

static bool run_and_check(EspbAotRuntimeModule *rt, bool check_ret, int64_t expected_i64, const char *tag) {
    const char *msg = "Hello from AOT Source API";
    Value args[3] = { ESPB_I32(1112), ESPB_PTR(msg), ESPB_PTR(NULL) };
    Value res_val;
    memset(&res_val, 0, sizeof(res_val));
    const int64_t t0 = esp_timer_get_time();
    EspbResult r = espb_aot_runtime_module_call(rt, "app_main", args, 3u, check_ret ? &res_val : NULL);
    const int64_t dt = esp_timer_get_time() - t0;
    printf("[AOT_E2E] %s mode=%d stale=%d ver=%lu crc=0x%08lx res=%d ret=%lld call_us=%lld\n",
           tag,
           (int)rt->exec_mode,
           (int)rt->stale_replaced,
           (unsigned long)rt->module_version,
           (unsigned long)rt->source_crc32,
           (int)r,
           (long long)res_val.i64,
           (long long)dt);
    return (r == ESPB_OK && (!check_ret || res_val.i64 == expected_i64));
}

typedef struct {
    const uint8_t *orig_data;
    size_t size;
    uint32_t module_id;
    uint32_t module_version;
    uint32_t acquire_calls;
    uint32_t release_calls;
} CustomCbCtx;

static EspbResult custom_probe(void *ctx, EspbAotSourceMeta *out_meta) {
    const CustomCbCtx *c = (const CustomCbCtx *)ctx;
    out_meta->module_id = c->module_id;
    out_meta->module_version = c->module_version;
    out_meta->source_crc32 = 0u;
    out_meta->source_size = c->size;
    return ESPB_OK;
}

static EspbResult custom_acquire(void *ctx, const uint8_t **out_data, size_t *out_size, EspbAotSourceMeta *out_meta) {
    CustomCbCtx *c = (CustomCbCtx *)ctx;
    uint8_t *copy = (uint8_t *)malloc(c->size);
    if (!copy) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memcpy(copy, c->orig_data, c->size);
    c->acquire_calls++;
    *out_data = copy;
    *out_size = c->size;
    if (out_meta) {
        out_meta->module_id = c->module_id;
        out_meta->module_version = c->module_version;
        out_meta->source_crc32 = 0u;
        out_meta->source_size = c->size;
    }
    return ESPB_OK;
}

static void custom_release(void *ctx, const uint8_t *data, size_t size) {
    (void)size;
    CustomCbCtx *c = (CustomCbCtx *)ctx;
    c->release_calls++;
    free((void *)(uintptr_t)data);
}

static bool run_boot1(void) {
    const size_t fib_sz = (size_t)(fib_espb_end - fib_espb_start);
    const size_t calls_sz = (size_t)(calls_espb_end - calls_espb_start);
    const size_t all_tests_sz = (size_t)(all_tests_espb_end - all_tests_espb_start);

    if (!write_file_bytes(AOT_E2E_FIB_VFS_PATH, fib_espb_start, fib_sz)) {
        return false;
    }

    EspbAotLoadOptions opts = espb_aot_default_load_options();

    /* 1. POSIX VFS source (SPIFFS here, identical adapter for LittleFS/FATFS/SD) */
    EspbAotModuleSource fib_src;
    EspbAotFileSourceCtx fib_ctx;
    espb_aot_source_init_file(&fib_src, &fib_ctx, AOT_E2E_MOD_ID_FIB, 1u, AOT_E2E_FIB_VFS_PATH);

    EspbAotRuntimeModule rt_fib;
    EspbResult r = espb_aot_load_or_compile(&fib_src, &opts, &rt_fib);
    if (r != ESPB_OK || rt_fib.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
        !verify_xip_pointers(&rt_fib, "boot1_fib") ||
        !run_and_check(&rt_fib, false, 0LL, "BOOT1_VFS_FIB")) {
        espb_aot_runtime_module_unload(&rt_fib);
        return false;
    }
    espb_aot_runtime_module_unload(&rt_fib);

    /* 2. Memory buffer source */
    EspbAotModuleSource call_src;
    EspbAotMemorySourceCtx call_ctx;
    espb_aot_source_init_memory(&call_src, &call_ctx, AOT_E2E_MOD_ID_CALL, 1u, calls_espb_start, calls_sz, 0u);

    EspbAotRuntimeModule rt_call;
    r = espb_aot_load_or_compile(&call_src, &opts, &rt_call);
    if (r != ESPB_OK || rt_call.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
        !verify_xip_pointers(&rt_call, "boot1_call") ||
        !run_and_check(&rt_call, true, 3794755490LL, "BOOT1_MEM_CALL")) {
        espb_aot_runtime_module_unload(&rt_call);
        return false;
    }
    espb_aot_runtime_module_unload(&rt_call);

    /* 3. Full 13_all_tests corpus: compile the paired HOT module to persistent AOT XIP. */
    EspbAotModuleSource all_tests_src;
    EspbAotMemorySourceCtx all_tests_ctx;
    espb_aot_source_init_memory(&all_tests_src, &all_tests_ctx, AOT_E2E_MOD_ID_ALL, 1u,
                                all_tests_espb_start, all_tests_sz, 0u);
    EspbAotRuntimeModule rt_all_tests;
    r = espb_aot_load_or_compile(&all_tests_src, &opts, &rt_all_tests);
    if (r != ESPB_OK || rt_all_tests.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
        !verify_xip_pointers(&rt_all_tests, "boot1_all_tests") ||
        !run_and_check(&rt_all_tests, false, 0LL, "BOOT1_AOT_13_ALL_TESTS")) {
        printf("[AOT_E2E] 13_all_tests compile/execute failed result=%d mode=%d size=%lu\n",
               (int)r, (int)rt_all_tests.exec_mode, (unsigned long)all_tests_sz);
        espb_aot_runtime_module_unload(&rt_all_tests);
        return false;
    }
    printf("[AOT_E2E] 13_all_tests AOT_XIP_COMPILED source_bytes=%lu\n", (unsigned long)all_tests_sz);
    espb_aot_runtime_module_unload(&rt_all_tests);

    if (!heap_caps_check_integrity_all(true)) {
        printf("[AOT_E2E] BOOT1 heap corrupted\n");
        return false;
    }

    printf("[AOT_E2E] BOOT1_COMPILED count=3 (includes 13_all_tests) rebooting\n");
    fflush(stdout);
    s_boot_magic = AOT_E2E_BOOT_MAGIC;
    s_boot_stage = 2u;
    esp_restart();
    return false;
}

static bool run_boot2(void) {
    const size_t fib_sz = (size_t)(fib_espb_end - fib_espb_start);
    const size_t calls_sz = (size_t)(calls_espb_end - calls_espb_start);
    const size_t all_tests_sz = (size_t)(all_tests_espb_end - all_tests_espb_start);
    EspbAotLoadOptions opts = espb_aot_default_load_options();

    /* 2A. Reuse XIP after reboot (VFS source + Memory source) */
    {
        EspbAotModuleSource fib_src;
        EspbAotFileSourceCtx fib_ctx;
        espb_aot_source_init_file(&fib_src, &fib_ctx, AOT_E2E_MOD_ID_FIB, 1u, AOT_E2E_FIB_VFS_PATH);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&fib_src, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_REUSED ||
            rt.stale_replaced ||
            !verify_xip_pointers(&rt, "boot2a_fib") ||
            !run_and_check(&rt, false, 0LL, "BOOT2A_XIP_REUSE_FIB")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);
    }
    {
        EspbAotModuleSource call_src;
        EspbAotMemorySourceCtx call_ctx;
        espb_aot_source_init_memory(&call_src, &call_ctx, AOT_E2E_MOD_ID_CALL, 1u, calls_espb_start, calls_sz, 0u);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&call_src, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_REUSED ||
            rt.stale_replaced ||
            !verify_xip_pointers(&rt, "boot2a_call") ||
            !run_and_check(&rt, true, 3794755490LL, "BOOT2A_XIP_REUSE_CALL")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);
    }

    /* 2A2. Reuse the complete 13_all_tests AOT module after reboot. */
    {
        EspbAotModuleSource all_tests_src;
        EspbAotMemorySourceCtx all_tests_ctx;
        espb_aot_source_init_memory(&all_tests_src, &all_tests_ctx, AOT_E2E_MOD_ID_ALL, 1u,
                                    all_tests_espb_start, all_tests_sz, 0u);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&all_tests_src, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_REUSED || rt.stale_replaced ||
            !verify_xip_pointers(&rt, "boot2a_all_tests") ||
            !run_and_check(&rt, false, 0LL, "BOOT2A_XIP_REUSE_13_ALL_TESTS")) {
            printf("[AOT_E2E] 13_all_tests XIP reuse failed\n");
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        printf("[AOT_E2E] 13_all_tests AOT_XIP_REUSED source_bytes=%lu\n", (unsigned long)all_tests_sz);
        espb_aot_runtime_module_unload(&rt);
    }

    /* 2B. Version upgrade v1 -> v2 (auto-recompile + A/B catalog replacement + reuse v2) */
    {
        EspbAotModuleSource fib_v2;
        EspbAotFileSourceCtx fib_v2_ctx;
        espb_aot_source_init_file(&fib_v2, &fib_v2_ctx, AOT_E2E_MOD_ID_FIB, 2u, AOT_E2E_FIB_VFS_PATH);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&fib_v2, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
            !rt.stale_replaced ||
            rt.module_version != 2u ||
            !verify_xip_pointers(&rt, "boot2b_v2_compile") ||
            !run_and_check(&rt, false, 0LL, "BOOT2B_VER_UPGRADE_V2")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);

        if (espb_aot_load_or_compile(&fib_v2, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_REUSED ||
            rt.module_version != 2u ||
            !run_and_check(&rt, false, 0LL, "BOOT2B_VER_REUSE_V2")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);
    }

    /* 2C. Same version (v1) but updated source_crc32 -> auto-recompile */
    {
        EspbAotModuleSource call_crc;
        EspbAotMemorySourceCtx call_crc_ctx;
        espb_aot_source_init_memory(&call_crc, &call_crc_ctx, AOT_E2E_MOD_ID_CALL, 1u, calls_espb_start, calls_sz, 0xCAFEBABEu);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&call_crc, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
            !rt.stale_replaced ||
            rt.source_crc32 != 0xCAFEBABEu ||
            !verify_xip_pointers(&rt, "boot2c_src_crc") ||
            !run_and_check(&rt, true, 3794755490LL, "BOOT2C_SRC_CRC_UPDATE")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);
    }

    /* 2D. Corrupt cached Flash AOT object (simulate stale/invalid cache) -> self-heal recompile */
    {
        EspbAotCatalogEntry entry;
        if (espb_aot_store_find(AOT_E2E_MOD_ID_CALL, &entry) != ESPB_OK) {
            printf("[AOT_E2E] BOOT2D store_find failed\n");
            return false;
        }
        const esp_partition_t *aot_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESPB_AOT_PARTITION_SUBTYPE, ESPB_AOT_PARTITION_LABEL);
        const uint32_t zero_word = 0u;
        if (!aot_part ||
            esp_partition_write(aot_part, entry.data_offset + offsetof(EspbAotModuleHeader, mod_crc32),
                                &zero_word, sizeof(zero_word)) != ESP_OK) {
            printf("[AOT_E2E] BOOT2D corrupt flash write failed\n");
            return false;
        }
        EspbAotModuleSource call_heal;
        EspbAotMemorySourceCtx call_heal_ctx;
        espb_aot_source_init_memory(&call_heal, &call_heal_ctx, AOT_E2E_MOD_ID_CALL, 1u, calls_espb_start, calls_sz, 0xCAFEBABEu);
        EspbAotRuntimeModule rt;
        if (espb_aot_load_or_compile(&call_heal, &opts, &rt) != ESPB_OK ||
            rt.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
            !rt.stale_replaced ||
            !verify_xip_pointers(&rt, "boot2d_heal") ||
            !run_and_check(&rt, true, 3794755490LL, "BOOT2D_CORRUPT_SELF_HEAL")) {
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        espb_aot_runtime_module_unload(&rt);
    }

    /* 2E. Fallback paths when AOT XIP is unavailable (XIP_ONLY on uncached ID) */
    {
        EspbAotModuleSource fib_uncached;
        EspbAotMemorySourceCtx fib_uncached_ctx;
        espb_aot_source_init_memory(&fib_uncached, &fib_uncached_ctx, AOT_E2E_MOD_ID_UNCACH, 1u, fib_espb_start, fib_sz, 0u);

        EspbAotLoadOptions jit_fb_opts = espb_aot_default_load_options();
        jit_fb_opts.policy = ESPB_AOT_POLICY_XIP_ONLY;
        jit_fb_opts.allow_jit_fallback = true;
        jit_fb_opts.allow_interp_fallback = false;
        EspbAotRuntimeModule rt_jit;
        if (espb_aot_load_or_compile(&fib_uncached, &jit_fb_opts, &rt_jit) != ESPB_OK ||
            rt_jit.exec_mode != ESPB_AOT_EXEC_JIT_FALLBACK ||
            !run_and_check(&rt_jit, false, 0LL, "BOOT2E_FALLBACK_JIT")) {
            espb_aot_runtime_module_unload(&rt_jit);
            return false;
        }
        espb_aot_runtime_module_unload(&rt_jit);

        EspbAotLoadOptions interp_fb_opts = espb_aot_default_load_options();
        interp_fb_opts.policy = ESPB_AOT_POLICY_XIP_ONLY;
        interp_fb_opts.allow_jit_fallback = false;
        interp_fb_opts.allow_interp_fallback = true;
        EspbAotRuntimeModule rt_interp;
        if (espb_aot_load_or_compile(&fib_uncached, &interp_fb_opts, &rt_interp) != ESPB_OK ||
            rt_interp.exec_mode != ESPB_AOT_EXEC_INTERP_FALLBACK ||
            !run_and_check(&rt_interp, false, 0LL, "BOOT2E_FALLBACK_INTERP")) {
            espb_aot_runtime_module_unload(&rt_interp);
            return false;
        }
        espb_aot_runtime_module_unload(&rt_interp);
    }

    /* 2F. Custom callback source lifecycle (probe/acquire/release) */
    {
        CustomCbCtx cctx = {
            .orig_data = calls_espb_start,
            .size = calls_sz,
            .module_id = AOT_E2E_MOD_ID_CUSTOM,
            .module_version = 1u,
            .acquire_calls = 0u,
            .release_calls = 0u,
        };
        EspbAotModuleSource csrc = {
            .ctx = &cctx,
            .probe = custom_probe,
            .acquire = custom_acquire,
            .release = custom_release,
        };
        EspbAotRuntimeModule rt_custom;
        if (espb_aot_load_or_compile(&csrc, &opts, &rt_custom) != ESPB_OK ||
            rt_custom.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED ||
            !verify_xip_pointers(&rt_custom, "boot2f_custom") ||
            !run_and_check(&rt_custom, true, 3794755490LL, "BOOT2F_CUSTOM_CB")) {
            espb_aot_runtime_module_unload(&rt_custom);
            return false;
        }
        espb_aot_runtime_module_unload(&rt_custom);
        if (cctx.acquire_calls != 1u || cctx.release_calls != 1u) {
            printf("[AOT_E2E] BOOT2F callback counts acq=%lu rel=%lu\n",
                   (unsigned long)cctx.acquire_calls, (unsigned long)cctx.release_calls);
            return false;
        }
    }

    /* 2G. Unified espb_src + espb_manager test:
     *     streaming chunked upload, A/B manifest persistence across re-init,
     *     ONESHOT + RESIDENT execution, zero-copy MMAP_DATA INTERP path,
     *     AOT XIP path, and resident call_export(). */
    {
        const esp_partition_t *src_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESPB_SRC_PARTITION_SUBTYPE, ESPB_SRC_PARTITION_LABEL);
        if (!src_part || esp_partition_erase_range(src_part, 0u, src_part->size) != ESP_OK) {
            printf("[AOT_E2E] BOOT2G espb_src erase failed\n");
            return false;
        }
        EspbManager *mgr = (EspbManager *)calloc(1u, sizeof(EspbManager));
        if (!mgr) {
            return false;
        }
        EspbMgrConfig mcfg = espb_mgr_default_config();
        mcfg.enable_aot_store = true;
        mcfg.auto_create_task = false;
        if (espb_mgr_init(mgr, &mcfg) != ESPB_OK) {
            printf("[AOT_E2E] BOOT2G mgr_init failed\n");
            free(mgr);
            return false;
        }
        /* Chunked upload of 11_fibonacci.jit.espb (0x2001) */
        EspbMgrUpload up;
        uint32_t fib_crc = 0u, call_crc = 0u;
        bool up_ok = (espb_mgr_upload_begin(mgr, &up, 0x2001u, 1u, fib_sz, 0u) == ESPB_OK);
        for (size_t off = 0u; up_ok && off < fib_sz; off += 256u) {
            const size_t n = ((fib_sz - off) > 256u) ? 256u : (fib_sz - off);
            up_ok = (espb_mgr_upload_chunk(mgr, &up, fib_espb_start + off, n) == ESPB_OK);
        }
        up_ok = up_ok && (espb_mgr_upload_commit(mgr, &up, 0u, &fib_crc) == ESPB_OK);
        /* Chunked upload of test_04_calls_calls.espb (0x2002) */
        up_ok = up_ok && (espb_mgr_upload_begin(mgr, &up, 0x2002u, 1u, calls_sz, 0u) == ESPB_OK);
        for (size_t off = 0u; up_ok && off < calls_sz; off += 192u) {
            const size_t n = ((calls_sz - off) > 192u) ? 192u : (calls_sz - off);
            up_ok = (espb_mgr_upload_chunk(mgr, &up, calls_espb_start + off, n) == ESPB_OK);
        }
        up_ok = up_ok && (espb_mgr_upload_commit(mgr, &up, 0u, &call_crc) == ESPB_OK);
        if (!up_ok) {
            printf("[AOT_E2E] BOOT2G streaming upload failed\n");
            espb_mgr_deinit(mgr);
            free(mgr);
            return false;
        }
        /* Persist manifest: 0x2001 ONESHOT (INTERP zero-copy), 0x2002 RESIDENT (AOT auto) */
        EspbMgrManifestEntry e_fib;
        memset(&e_fib, 0, sizeof(e_fib));
        e_fib.module_id = 0x2001u;
        e_fib.module_version = 1u;
        e_fib.source_crc32 = fib_crc;
        e_fib.order = 10u;
        e_fib.role = ESPB_MGR_ROLE_ONESHOT;
        e_fib.exec_policy = ESPB_MGR_EXEC_INTERP;
        e_fib.source_mode = ESPB_MGR_SRC_MMAP_ZERO_COPY;
        e_fib.flags = (uint8_t)(ESPB_MGR_FLAG_ENABLED | ESPB_MGR_FLAG_AUTO_START);

        EspbMgrManifestEntry e_call;
        memset(&e_call, 0, sizeof(e_call));
        e_call.module_id = 0x2002u;
        e_call.module_version = 1u;
        e_call.source_crc32 = call_crc;
        e_call.order = 20u;
        e_call.role = ESPB_MGR_ROLE_RESIDENT;
        e_call.exec_policy = ESPB_MGR_EXEC_AUTO;
        e_call.source_mode = ESPB_MGR_SRC_MMAP_ZERO_COPY;
        e_call.flags = (uint8_t)(ESPB_MGR_FLAG_ENABLED | ESPB_MGR_FLAG_AUTO_START);

        if (espb_mgr_upsert_entry(mgr, &e_fib) != ESPB_OK ||
            espb_mgr_upsert_entry(mgr, &e_call) != ESPB_OK) {
            printf("[AOT_E2E] BOOT2G manifest save failed\n");
            espb_mgr_deinit(mgr);
            free(mgr);
            return false;
        }

        /* Re-init manager to prove manifest persists in espb_src across restart. */
        espb_mgr_deinit(mgr);
        if (espb_mgr_init(mgr, &mcfg) != ESPB_OK) {
            printf("[AOT_E2E] BOOT2G mgr re-init failed\n");
            free(mgr);
            return false;
        }
        EspbMgrManifest *reloaded = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
        if (!reloaded) {
            espb_mgr_deinit(mgr);
            free(mgr);
            return false;
        }
        uint32_t seq_count = 0u;
        const EspbResult gm_res = espb_mgr_get_manifest(mgr, reloaded);
        const uint16_t reloaded_count = reloaded->count;
        free(reloaded);
        if (gm_res != ESPB_OK || reloaded_count != 2u ||
            espb_mgr_run_sequence(mgr, &seq_count) != ESPB_OK || seq_count != 2u ||
            espb_mgr_get_active_count(mgr) != 1u) {
            printf("[AOT_E2E] BOOT2G sequence failed count=%u seq=%lu active=%lu\n",
                   (unsigned)reloaded_count, (unsigned long)seq_count,
                   (unsigned long)espb_mgr_get_active_count(mgr));
            espb_mgr_deinit(mgr);
            free(mgr);
            return false;
        }

        const char *msg = "Hello from AOT Source API";
        Value args[3] = { ESPB_I32(1112), ESPB_PTR(msg), ESPB_PTR(NULL) };
        Value res_val;
        memset(&res_val, 0, sizeof(res_val));
        const EspbResult cr = espb_mgr_call_export(mgr, 0x2002u, "app_main", args, 3u, &res_val);

        /* Host-bridge registration for bytecode-callable espb_c_* symbols */
        espb_contract_host_bind_manager(mgr);
        espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM);
        const bool sym_ok = (espb_lookup_host_symbol(ESPB_CONTRACT_HOST_MODULE_NUM, "espb_c_bind") == (const void *)&espb_c_bind) &&
                            (espb_lookup_host_symbol(ESPB_CONTRACT_HOST_MODULE_NUM, "espb_c_call_i32") == (const void *)&espb_c_call_i32) &&
                            (espb_lookup_host_symbol(ESPB_CONTRACT_HOST_MODULE_NUM, "espb_c_emit_i32") == (const void *)&espb_c_emit_i32);

        /* Opt-in contract verification + simultaneous resident 0x2001 & 0x2002 on esp32/esp32c3 */
        TestContractCtx cctx;
        memset(&cctx, 0, sizeof(cctx));
        const bool empty_before = espb_mgr_contract_is_empty(mgr, 0x2002u);
        const EspbContractDesc ctable[3] = {
            ESPB_CONTRACT_EXPORT_FN(1u, "entry", "app_main"),
            ESPB_CONTRACT_NATIVE_FN(2u, "add", test_contract_add, &cctx),
            ESPB_CONTRACT_CB_SLOT(3u, "on_event"),
        };
        bool contract_ok = empty_before &&
            (espb_mgr_contract_register_table(mgr, 0x2002u, 1u, ctable, 3u) == ESPB_OK) &&
            (espb_mgr_contract_get_count(mgr, 0x2002u) == 3u) &&
            (espb_mgr_contract_get_abi_version(mgr, 0x2002u) == 1u);

        e_fib.role = ESPB_MGR_ROLE_RESIDENT;
        strncpy(e_fib.entry_name, "app_main", sizeof(e_fib.entry_name) - 1u);
        const EspbResult ur = espb_mgr_upsert_entry(mgr, &e_fib);
        const EspbResult ir = (ur == ESPB_OK)
            ? espb_mgr_run_module(mgr, 0x2001u, args, 3u, NULL)
            : ur;
        contract_ok = contract_ok && sym_ok && (ir == ESPB_OK) && espb_mgr_contract_is_empty(mgr, 0x2001u);

        EspbContractHandle h_entry, h_add;
        EspbContractSubHandle sub_mod, sub_host;
        Value c_entry_res, c_add_res;
        memset(&h_entry, 0, sizeof(h_entry));
        memset(&h_add, 0, sizeof(h_add));
        memset(&sub_mod, 0, sizeof(sub_mod));
        memset(&sub_host, 0, sizeof(sub_host));
        memset(&c_entry_res, 0, sizeof(c_entry_res));
        memset(&c_add_res, 0, sizeof(c_add_res));
        Value add_args[2] = { ESPB_I32(19), ESPB_I32(23) };
        Value ev_arg = ESPB_I32(77);

        contract_ok = contract_ok &&
            (espb_mgr_contract_bind(mgr, 0x2001u, 0x2002u, 1u, 1u, &h_entry) == ESPB_OK) &&
            (espb_mgr_contract_bind_by_name(mgr, ESPB_CONTRACT_HOST_ID, 0x2002u, 1u, "add", &h_add) == ESPB_OK) &&
            (espb_mgr_contract_call(mgr, &h_entry, args, 3u, &c_entry_res) == ESPB_OK) &&
            (c_entry_res.i64 == 3794755490LL) &&
            (espb_mgr_contract_call(mgr, &h_add, add_args, 2u, &c_add_res) == ESPB_OK) &&
            (c_add_res.i32 == 42) && (cctx.add_calls == 1) &&
            (espb_mgr_contract_subscribe_native(mgr, 0x2001u, 0x2002u, 3u, test_contract_on_event, &cctx, &sub_mod) == ESPB_OK) &&
            (espb_mgr_contract_subscribe_native(mgr, ESPB_CONTRACT_HOST_ID, 0x2002u, 3u, test_contract_on_event, &cctx, &sub_host) == ESPB_OK) &&
            (espb_mgr_contract_emit(mgr, 0x2002u, 3u, &ev_arg, 1u) == ESPB_OK) &&
            (cctx.cb_calls == 2) && (cctx.last_cb_val == 77) &&
            (espb_mgr_stop_module(mgr, 0x2002u) == ESPB_ERR_INVALID_STATE) &&
            (espb_mgr_contract_get_refcount(mgr, 0x2002u) == 4u);

        /* Verify host-bridge pool slot auto-cleanup when consumer module stops without unbind */
        int32_t bh_mod = espb_c_bind(0x2001u, 0x2002u, 1u, 2u);
        int32_t b_out = 0;
        contract_ok = contract_ok && (bh_mod >= 0) &&
            (espb_mgr_contract_get_refcount(mgr, 0x2002u) == 5u);

        contract_ok = contract_ok &&
            (espb_mgr_stop_module(mgr, 0x2001u) == ESPB_OK) &&
            (espb_mgr_contract_get_refcount(mgr, 0x2002u) == 2u) &&
            (espb_c_call_i32(bh_mod, 2, 1, 2, 0, &b_out) == ESPB_ERR_INVALID_STATE) &&
            (espb_mgr_contract_emit(mgr, 0x2002u, 3u, &ev_arg, 1u) == ESPB_OK) &&
            (cctx.cb_calls == 3);

        /* Verify real .espb bytecode importing espb_c_is_empty via module_num=0 fallback -> table 2 */
        static const uint8_t s_contract_fallback_espb[157] = {
            0x45, 0x53, 0x50, 0x42, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x01, 0x01, 0x00, 0x00, 0x4E, 0x00,
            0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00, 0x56, 0x00,
            0x00, 0x00, 0x1A, 0x00, 0x00, 0x00, 0x03, 0x03, 0x00, 0x00, 0x70, 0x00,
            0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x05, 0x07, 0x00, 0x00, 0x76, 0x00,
            0x00, 0x00, 0x13, 0x00, 0x00, 0x00, 0x06, 0x0A, 0x00, 0x00, 0x89, 0x00,
            0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
            0x01, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F,
            0x00, 0x65, 0x73, 0x70, 0x62, 0x5F, 0x63, 0x5F, 0x69, 0x73, 0x5F, 0x65,
            0x6D, 0x70, 0x74, 0x79, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
            0x00, 0x00, 0x08, 0x00, 0x61, 0x70, 0x70, 0x5F, 0x6D, 0x61, 0x69, 0x6E,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00,
            0x0F,
        };
        espb_handle_t fb_h = NULL;
        Value fb_arg_nonempty = ESPB_I32(0x2002u);
        Value fb_arg_empty = ESPB_I32(0x2001u);
        Value fb_res_nonempty, fb_res_empty;
        memset(&fb_res_nonempty, 0, sizeof(fb_res_nonempty));
        memset(&fb_res_empty, 0, sizeof(fb_res_empty));
        bool fb_ok = (espb_load_module(s_contract_fallback_espb, sizeof(s_contract_fallback_espb), &fb_h) == ESPB_OK) &&
            (espb_call_function_sync(fb_h, "app_main", &fb_arg_nonempty, 1u, &fb_res_nonempty) == ESPB_OK) &&
            (fb_res_nonempty.i32 == 0) &&
            (espb_call_function_sync(fb_h, "app_main", &fb_arg_empty, 1u, &fb_res_empty) == ESPB_OK) &&
            (fb_res_empty.i32 == 1);
        if (fb_h) {
            espb_unload_module(fb_h);
        }
        contract_ok = contract_ok && fb_ok;

        /* Verify host-owned espb_c_* bridge end-to-end */
        int32_t bh = espb_c_bind(ESPB_CONTRACT_HOST_ID, 0x2002u, 1u, 2u);
        contract_ok = contract_ok && (bh >= 0) &&
            (espb_c_call_i32(bh, 2, 30, 12, 0, &b_out) == ESPB_OK) && (b_out == 42) &&
            (espb_c_emit_i32(0x2002u, 3u, 1, 91, 0, 0) == ESPB_OK) &&
            (cctx.last_cb_val == 91);
        espb_c_unbind(bh);

        /* Two independently uploaded .espb modules interact only through the
         * bytecode-callable Contract Host API (bind -> call -> subscribe -> emit). */
        const size_t provider_sz = (size_t)(contract_provider_espb_end - contract_provider_espb_start);
        const size_t consumer_sz = (size_t)(contract_consumer_espb_end - contract_consumer_espb_start);
        uint32_t provider_crc = 0u, consumer_crc = 0u;
        const EspbResult put_provider = espb_mgr_put_module(mgr, 0x2101u, 1u,
                                                              contract_provider_espb_start, provider_sz, 0u,
                                                              &provider_crc);
        const EspbResult put_consumer = espb_mgr_put_module(mgr, 0x2102u, 1u,
                                                              contract_consumer_espb_start, consumer_sz, 0u,
                                                              &consumer_crc);
        EspbMgrManifestEntry e_provider;
        memset(&e_provider, 0, sizeof(e_provider));
        e_provider.module_id = 0x2101u;
        e_provider.module_version = 1u;
        e_provider.source_crc32 = provider_crc;
        e_provider.order = 30u;
        e_provider.role = ESPB_MGR_ROLE_RESIDENT;
        e_provider.exec_policy = ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE;
        e_provider.source_mode = ESPB_MGR_SRC_MMAP_ZERO_COPY;
        e_provider.flags = ESPB_MGR_FLAG_ENABLED;
        memcpy(e_provider.entry_name, "app_main", sizeof("app_main"));
        EspbMgrManifestEntry e_consumer;
        memset(&e_consumer, 0, sizeof(e_consumer));
        e_consumer.module_id = 0x2102u;
        e_consumer.module_version = 1u;
        e_consumer.source_crc32 = consumer_crc;
        e_consumer.order = 40u;
        e_consumer.role = ESPB_MGR_ROLE_RESIDENT;
        e_consumer.exec_policy = ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE;
        e_consumer.source_mode = ESPB_MGR_SRC_MMAP_ZERO_COPY;
        e_consumer.flags = ESPB_MGR_FLAG_ENABLED;
        memcpy(e_consumer.entry_name, "app_main", sizeof("app_main"));
        const EspbResult entry_provider = (put_provider == ESPB_OK && put_consumer == ESPB_OK)
            ? espb_mgr_upsert_entry(mgr, &e_provider) : ESPB_ERR_INVALID_STATE;
        const EspbResult entry_consumer = (entry_provider == ESPB_OK)
            ? espb_mgr_upsert_entry(mgr, &e_consumer) : ESPB_ERR_INVALID_STATE;
        Value provider_result, consumer_result;
        memset(&provider_result, 0, sizeof(provider_result));
        memset(&consumer_result, 0, sizeof(consumer_result));
        const EspbResult run_provider = (entry_consumer == ESPB_OK)
            ? espb_mgr_run_module(mgr, 0x2101u, NULL, 0u, &provider_result) : ESPB_ERR_INVALID_STATE;
        const uint32_t provider_count = espb_mgr_contract_get_count(mgr, 0x2101u);
        const uint16_t provider_abi = espb_mgr_contract_get_abi_version(mgr, 0x2101u);
        const bool provider_ok = (run_provider == ESPB_OK) && (provider_result.i32 == 0) &&
                                 (provider_count == 2u) && (provider_abi == 1u);
        const EspbResult run_consumer = provider_ok
            ? espb_mgr_run_module(mgr, 0x2102u, NULL, 0u, &consumer_result) : ESPB_ERR_INVALID_STATE;
        const uint32_t provider_refs = espb_mgr_contract_get_refcount(mgr, 0x2101u);
        const bool consumer_ok = (run_consumer == ESPB_OK) && (consumer_result.i32 == 119) &&
                                 (provider_refs == 0u);
        const EspbResult stop_consumer = (run_consumer == ESPB_OK)
            ? espb_mgr_stop_module(mgr, 0x2102u) : ESPB_ERR_INVALID_STATE;
        const EspbResult stop_provider = (run_provider == ESPB_OK)
            ? espb_mgr_stop_module(mgr, 0x2101u) : ESPB_ERR_INVALID_STATE;
        const bool pair_ok = (put_provider == ESPB_OK) && (put_consumer == ESPB_OK) &&
                             (entry_provider == ESPB_OK) && (entry_consumer == ESPB_OK) &&
                             provider_ok && consumer_ok &&
                             (stop_consumer == ESPB_OK) && (stop_provider == ESPB_OK);
        printf("[AOT_E2E] BYTECODE_CONTRACT_DIAG put=%d/%d entry=%d/%d runp=%d retp=%ld count=%lu abi=%u runc=%d retc=%ld refs=%lu stop=%d/%d\n",
               (int)put_provider, (int)put_consumer, (int)entry_provider, (int)entry_consumer,
               (int)run_provider, (long)provider_result.i32, (unsigned long)provider_count,
               (unsigned)provider_abi, (int)run_consumer, (long)consumer_result.i32,
               (unsigned long)provider_refs, (int)stop_consumer, (int)stop_provider);
        printf("[AOT_E2E] BYTECODE_CONTRACT_PAIR provider=%u consumer=%u result=%ld mode=%s PASS=%d\n",
               (unsigned)provider_sz, (unsigned)consumer_sz,
               (long)consumer_result.i32, pair_ok ? "AOT_XIP" : "NOT_AOT_XIP", (int)pair_ok);
        contract_ok = contract_ok && pair_ok;

        EspbContractHandle stale_h = h_add;
        espb_mgr_contract_unsubscribe(mgr, &sub_host);
        espb_mgr_contract_unbind(mgr, &h_add);
        contract_ok = contract_ok &&
            (espb_mgr_contract_get_refcount(mgr, 0x2002u) == 0u) &&
            (espb_mgr_stop_module(mgr, 0x2002u) == ESPB_OK) &&
            (espb_mgr_contract_call(mgr, &stale_h, add_args, 2u, &c_add_res) == ESPB_ERR_INVALID_STATE);

        (void)espb_mgr_stop_all(mgr);
        const uint32_t active_after = espb_mgr_get_active_count(mgr);
        espb_mgr_deinit(mgr);
        free(mgr);

        if (cr != ESPB_OK || res_val.i64 != 3794755490LL || ir != ESPB_OK ||
            !contract_ok || active_after != 0u) {
            printf("[AOT_E2E] BOOT2G exec failed cr=%d ret=%lld ir=%d contract=%d active=%lu\n",
                   (int)cr, (long long)res_val.i64, (int)ir, (int)contract_ok,
                   (unsigned long)active_after);
            return false;
        }
        printf("[AOT_E2E] BOOT2G_UNIFIED_MANAGER seq=%lu call_ret=%lld fib_interp_res=%d contract=1 active_after=%lu\n",
               (unsigned long)seq_count, (long long)res_val.i64, (int)ir, (unsigned long)active_after);
    }

    const bool heap_ok = heap_caps_check_integrity_all(true);
    printf("[AOT_E2E] BOOT2_ALL_CHECKS heap_ok=%d\n", (int)heap_ok);
    return heap_ok;
}

void app_main(void) {
    if (espb_aot_got_init() != ESPB_OK) {
        printf("[AOT_E2E] got_init_failed\n");
        printf("[AOT_E2E] RESULT=FAIL\n");
        return;
    }
    /* Keep the dedicated test store only across the explicit boot1 -> boot2 reboot. */
    const bool is_boot2 = (s_boot_magic == AOT_E2E_BOOT_MAGIC && s_boot_stage == 2u);
    if (!is_boot2) {
        const esp_partition_t *aot_part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, ESPB_AOT_PARTITION_LABEL);
        if (!aot_part || esp_partition_erase_range(aot_part, 0u, aot_part->size) != ESP_OK) {
            printf("[AOT_E2E] fresh-store erase failed\n");
            printf("[AOT_E2E] RESULT=FAIL\n");
            return;
        }
        s_boot_magic = 0u;
        s_boot_stage = 0u;
        printf("[AOT_E2E] fresh AOT test store erased (%lu bytes)\n",
               (unsigned long)aot_part->size);
    }

    if (espb_aot_store_init(ESPB_AOT_PARTITION_LABEL) != ESPB_OK) {
        printf("[AOT_E2E] store_init_failed\n");
        printf("[AOT_E2E] RESULT=FAIL\n");
        return;
    }
    if (!mount_modules_vfs()) {
        printf("[AOT_E2E] RESULT=FAIL\n");
        return;
    }

    iram_pool_init_wrapper();
    espb_callback_system_init();
    init_cpp_symbols();
    espb_register_symbol_table(0, s_test_named_symbols);

    if (!is_boot2) {
        if (!run_boot1()) {
            printf("[AOT_E2E] RESULT=FAIL\n");
        }
        return;
    }

    s_boot_stage = 3u;
    if (run_boot2()) {
        printf("[AOT_E2E] RESULT=PASS\n");
    } else {
        printf("[AOT_E2E] RESULT=FAIL\n");
    }
}

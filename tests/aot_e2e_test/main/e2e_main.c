/*
 * End-to-end AOT on-device vertical slice test (QEMU / hardware):
 *   Boot 1: parse & instantiate real .espb modules, compile into espb_aot
 *           (contiguous XIP + fixed RAM GOT ABI v1), commit atomically,
 *           then perform a real esp_restart().
 *   Boot 2: initialize GOT + store, preload both modules directly from Flash
 *           XIP (zero JIT compile), verify every jit_code pointer lies inside
 *           the mapped Flash window (not IRAM), execute app_main via GOT,
 *           verify heap integrity, and print [AOT_E2E] RESULT=PASS.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "espb_aot.h"
#include "espb_api.h"
#include "espb_callback_system.h"
#include "espb_host_symbols.h"
#include "espb_interpreter.h"
#include "espb_jit_dispatcher.h"

extern void iram_pool_init_wrapper(void);

extern const uint8_t fib_espb_start[] asm("_binary_11_fibonacci_jit_espb_start");
extern const uint8_t fib_espb_end[] asm("_binary_11_fibonacci_jit_espb_end");
extern const uint8_t calls_espb_start[] asm("_binary_test_04_calls_calls_espb_start");
extern const uint8_t calls_espb_end[] asm("_binary_test_04_calls_calls_espb_end");

#define AOT_E2E_BOOT_MAGIC  0xA07E2E01u
#define AOT_E2E_MOD_ID_FIB  0x1100F1B0u
#define AOT_E2E_MOD_ID_CALL 0x0400CA11u
#define AOT_E2E_MOD_VER     1u

RTC_NOINIT_ATTR static uint32_t s_boot_magic;
RTC_NOINIT_ATTR static uint32_t s_boot_stage;

typedef struct {
    const char *name;
    uint32_t module_id;
    const uint8_t *data;
    size_t size;
} E2eModuleSpec;

static const EspbSymbol s_test_named_symbols[] = {
    {"printf", (const void *)&printf},
    {"puts", (const void *)&puts},
    {"putchar", (const void *)&putchar},
    ESP_ELFSYM_END
};

static uint32_t count_func_imports(const EspbModule *mod) {
    uint32_t n = 0u;
    for (uint32_t i = 0; i < mod->num_imports; ++i) {
        if (mod->imports[i].kind == ESPB_IMPORT_KIND_FUNC) {
            ++n;
        }
    }
    return n;
}

static bool find_export_func(const EspbModule *mod, const char *name, uint32_t *out_global_idx) {
    const uint32_t func_imports = count_func_imports(mod);
    for (uint32_t i = 0; i < mod->num_exports; ++i) {
        if (mod->exports[i].kind == ESPB_IMPORT_KIND_FUNC &&
            strcmp(mod->exports[i].name, name) == 0) {
            *out_global_idx = mod->exports[i].index + func_imports;
            return true;
        }
    }
    return false;
}

static void init_espb_runtime_once(void) {
    iram_pool_init_wrapper();
    espb_callback_system_init();
    init_cpp_symbols();
    espb_register_symbol_table(0, s_test_named_symbols);
}

static bool run_boot1_compile(const E2eModuleSpec *specs, size_t count) {
    printf("[AOT_E2E] BOOT1 starting (count=%u, got_base=0x%08lx)\n",
           (unsigned)count, (unsigned long)ESPB_AOT_GOT_BASE);

    for (size_t i = 0; i < count; ++i) {
        const E2eModuleSpec *s = &specs[i];
        EspbModule *mod = NULL;
        EspbInstance *inst = NULL;
        EspbResult res = espb_parse_module(&mod, s->data, s->size);
        if (res != ESPB_OK || !mod) {
            printf("[AOT_E2E] BOOT1 parse_failed name=%s res=%d\n", s->name, (int)res);
            return false;
        }
        res = espb_instantiate(&inst, mod);
        if (res != ESPB_OK || !inst) {
            printf("[AOT_E2E] BOOT1 instantiate_failed name=%s res=%d\n", s->name, (int)res);
            espb_free_module(mod);
            return false;
        }
        const int64_t t0 = esp_timer_get_time();
        res = espb_aot_compile_module(inst, s->module_id, AOT_E2E_MOD_VER);
        const int64_t elapsed_us = esp_timer_get_time() - t0;
        espb_free_instance(inst);
        espb_free_module(mod);
        if (res != ESPB_OK) {
            printf("[AOT_E2E] BOOT1 compile_failed name=%s res=%d\n", s->name, (int)res);
            return false;
        }
        EspbAotCatalogEntry entry;
        res = espb_aot_store_find(s->module_id, &entry);
        if (res != ESPB_OK) {
            printf("[AOT_E2E] BOOT1 find_failed name=%s res=%d\n", s->name, (int)res);
            return false;
        }
        printf("[AOT_E2E] BOOT1_MODULE name=%s id=0x%08lx ver=%lu off=0x%lx size=%lu crc=0x%08lx us=%lld\n",
               s->name,
               (unsigned long)s->module_id,
               (unsigned long)entry.module_version,
               (unsigned long)entry.data_offset,
               (unsigned long)entry.total_size,
               (unsigned long)entry.mod_crc32,
               (long long)elapsed_us);
    }

    if (!heap_caps_check_integrity_all(true)) {
        printf("[AOT_E2E] BOOT1 heap_corrupted\n");
        return false;
    }

    printf("[AOT_E2E] BOOT1_COMPILED count=%u rebooting\n", (unsigned)count);
    fflush(stdout);
    s_boot_magic = AOT_E2E_BOOT_MAGIC;
    s_boot_stage = 2u;
    esp_restart();
    return false;
}

static bool run_boot2_xip_exec(const E2eModuleSpec *specs, size_t count) {
    printf("[AOT_E2E] BOOT2 starting after reboot (count=%u, got_base=0x%08lx)\n",
           (unsigned)count, (unsigned long)ESPB_AOT_GOT_BASE);

    const char *msg = "Hello from AOT XIP";
    Value args[3] = { ESPB_I32(1112), ESPB_PTR(msg), ESPB_PTR(NULL) };

    for (size_t i = 0; i < count; ++i) {
        const E2eModuleSpec *s = &specs[i];
        EspbModule *mod = NULL;
        EspbInstance *inst = NULL;
        EspbAotModuleHandle aot_handle;
        memset(&aot_handle, 0, sizeof(aot_handle));

        EspbResult res = espb_parse_module(&mod, s->data, s->size);
        if (res != ESPB_OK || !mod) {
            printf("[AOT_E2E] BOOT2 parse_failed name=%s res=%d\n", s->name, (int)res);
            return false;
        }

        /* Register one-shot XIP preload so espb_instantiate() skips JIT compilation. */
        espb_aot_set_preload_module(s->module_id, AOT_E2E_MOD_VER, &aot_handle);
        const int64_t t0 = esp_timer_get_time();
        res = espb_instantiate(&inst, mod);
        const int64_t load_us = esp_timer_get_time() - t0;
        if (res != ESPB_OK || !inst) {
            printf("[AOT_E2E] BOOT2 instantiate_failed name=%s res=%d\n", s->name, (int)res);
            espb_free_module(mod);
            return false;
        }

        if (!aot_handle.is_mapped || aot_handle.func_count == 0u) {
            printf("[AOT_E2E] BOOT2 xip_not_mapped name=%s mapped=%d funcs=%lu\n",
                   s->name, (int)aot_handle.is_mapped, (unsigned long)aot_handle.func_count);
            espb_aot_unload_module(inst, &aot_handle);
            espb_free_instance(inst);
            espb_free_module(mod);
            return false;
        }

        const uintptr_t map_base = (uintptr_t)aot_handle.mapped_base;
        const uintptr_t map_end = map_base + aot_handle.mapped_size;
        uint32_t xip_funcs = 0u;
        for (uint32_t f = 0; f < mod->num_functions; ++f) {
            const EspbFunctionBody *b = &mod->function_bodies[f];
            if (b->is_jit_compiled) {
                const uintptr_t p = (uintptr_t)b->jit_code;
                if (p < map_base || p >= map_end || esp_ptr_in_iram(b->jit_code)) {
                    printf("[AOT_E2E] BOOT2 bad_func_ptr name=%s f=%lu ptr=%p range=[%p,%p) in_iram=%d\n",
                           s->name, (unsigned long)f, b->jit_code,
                           (void *)map_base, (void *)map_end, (int)esp_ptr_in_iram(b->jit_code));
                    espb_aot_unload_module(inst, &aot_handle);
                    espb_free_instance(inst);
                    espb_free_module(mod);
                    return false;
                }
                ++xip_funcs;
            }
        }
        printf("[AOT_E2E] BOOT2_XIP_LOADED name=%s id=0x%08lx funcs=%lu/%lu base=%p size=%u load_us=%lld\n",
               s->name,
               (unsigned long)s->module_id,
               (unsigned long)xip_funcs,
               (unsigned long)mod->num_functions,
               aot_handle.mapped_base,
               (unsigned)aot_handle.mapped_size,
               (long long)load_us);

        uint32_t entry_idx = 0u;
        if (!find_export_func(mod, "app_main", &entry_idx)) {
            printf("[AOT_E2E] BOOT2 app_main_not_found name=%s\n", s->name);
            espb_aot_unload_module(inst, &aot_handle);
            espb_free_instance(inst);
            espb_free_module(mod);
            return false;
        }

        EspbResult call_res = ESPB_ERR_RUNTIME_ERROR;
        Value result_val;
        memset(&result_val, 0, sizeof(result_val));
        const int64_t c0 = esp_timer_get_time();
        const bool ran_direct_xip = espb_try_call_jit_compiled(inst, entry_idx, args, &result_val, &call_res);
        const int64_t call_us = esp_timer_get_time() - c0;

        printf("[AOT_E2E] BOOT2_EXEC name=%s direct_xip=%d res=%d ret_i64=%lld call_us=%lld\n",
               s->name, (int)ran_direct_xip, (int)call_res,
               (long long)result_val.i64, (long long)call_us);

        espb_aot_unload_module(inst, &aot_handle);
        espb_free_instance(inst);
        espb_free_module(mod);

        if (!ran_direct_xip || call_res != ESPB_OK) {
            printf("[AOT_E2E] BOOT2 exec_failed name=%s direct_xip=%d res=%d\n",
                   s->name, (int)ran_direct_xip, (int)call_res);
            return false;
        }
    }

    const bool heap_ok = heap_caps_check_integrity_all(true);
    printf("[AOT_E2E] BOOT2_HEAP ok=%d\n", (int)heap_ok);
    return heap_ok;
}

void app_main(void) {
    const E2eModuleSpec specs[] = {
        {
            "11_fibonacci.jit.espb",
            AOT_E2E_MOD_ID_FIB,
            fib_espb_start,
            (size_t)(fib_espb_end - fib_espb_start),
        },
        {
            "test_04_calls_calls.espb",
            AOT_E2E_MOD_ID_CALL,
            calls_espb_start,
            (size_t)(calls_espb_end - calls_espb_start),
        },
    };
    const size_t spec_count = sizeof(specs) / sizeof(specs[0]);

    if (espb_aot_got_init() != ESPB_OK) {
        printf("[AOT_E2E] got_init_failed\n");
        printf("[AOT_E2E] RESULT=FAIL\n");
        return;
    }
    if (espb_aot_store_init(ESPB_AOT_PARTITION_LABEL) != ESPB_OK) {
        printf("[AOT_E2E] store_init_failed\n");
        printf("[AOT_E2E] RESULT=FAIL\n");
        return;
    }
    init_espb_runtime_once();

    const bool is_boot2 = (s_boot_magic == AOT_E2E_BOOT_MAGIC && s_boot_stage == 2u);
    if (!is_boot2) {
        if (!run_boot1_compile(specs, spec_count)) {
            printf("[AOT_E2E] RESULT=FAIL\n");
        }
        return;
    }

    /* Prevent reboot loops if Boot 2 ever resets unexpectedly. */
    s_boot_stage = 3u;
    if (run_boot2_xip_exec(specs, spec_count)) {
        printf("[AOT_E2E] RESULT=PASS\n");
    } else {
        printf("[AOT_E2E] RESULT=FAIL\n");
    }
}

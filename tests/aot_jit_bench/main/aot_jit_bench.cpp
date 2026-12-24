#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "espb_api.h"
#include "espb_interpreter_runtime.h"
#include "espb_jit_precompile.h"
#include "espb_aot.h"
#include "espb_embedded_modules.h"
#include "esp_cpu.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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
extern "C" uint32_t espb_native_bench_ssa_leaf(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_fibonacci(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_register_pressure(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_i64_register_pressure(uint32_t, uint32_t);
extern "C" uint64_t espb_native_bench_i64_call_live_through(uint32_t, uint32_t);

static uint64_t native_ssa_leaf(uint32_t left, uint32_t right)
{
    return (uint64_t)espb_native_bench_ssa_leaf(left, right);
}

namespace {

constexpr uint32_t kIterations = 1024u;
constexpr uint32_t kSeed = 0x13579bdfu;
constexpr size_t kSamples = 7u;
constexpr uint32_t kBootMagic = 0xA07B2026u;
constexpr uint32_t kModuleIdBase = 0xB1000000u;

struct BenchCase {
    const char *name;
    const char *stem;
    NativeBenchFunction native;
};

const BenchCase kCases[] = {
    {"arithmetic", "01_arithmetic", espb_native_bench_arithmetic},
    {"branches", "02_branches", espb_native_bench_branches},
    {"memory", "03_memory", espb_native_bench_memory},
    {"calls", "04_calls", espb_native_bench_calls},
    {"mul_imm", "05_mul_imm", espb_native_bench_mul_imm},
    {"ssa_leaf", "06_ssa_leaf", native_ssa_leaf},
    {"register_pressure", "08_register_pressure", espb_native_bench_register_pressure},
    {"i64_register_pressure", "09_i64_register_pressure", espb_native_bench_i64_register_pressure},
    {"i64_call_live_through", "10_i64_call_live_through", espb_native_bench_i64_call_live_through},
    {"fibonacci", "07_fibonacci", espb_native_bench_fibonacci},
};

RTC_NOINIT_ATTR uint32_t s_boot_magic;
RTC_NOINIT_ATTR uint32_t s_boot_stage;

struct StandardMetrics {
    uint64_t load_us = 0;
    uint64_t compile_us = 0;
    uint32_t first_call_cycles = 0;
    uint32_t cycles = 0;
    size_t code_bytes = 0;
    uint32_t compact_count = 0;
    uint32_t heap_before = 0;
    uint32_t heap_after_unload = 0;
};

struct AotMetrics {
    uint64_t load_us = 0;
    uint32_t first_call_cycles = 0;
    uint32_t cycles = 0;
    uint32_t code_bytes = 0;
    uint32_t object_bytes = 0;
    uint32_t flash_alloc_bytes = 0;
    uint32_t data_offset = 0;
    uint32_t compact_count = 0;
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
    return samples[kSamples / 2u];
}

const EspbEmbeddedModule *find_module(const char *name)
{
    for (size_t i = 0; i < espb_bench_module_count; ++i) {
        if (strcmp(espb_bench_modules[i].name, name) == 0) {
            return &espb_bench_modules[i];
        }
    }
    return nullptr;
}

bool find_pair(const BenchCase &test,
               const EspbEmbeddedModule **out_interp,
               const EspbEmbeddedModule **out_jit)
{
    char interp_name[96];
    char jit_name[96];
    snprintf(interp_name, sizeof(interp_name), "bench_interp__%s.espb", test.stem);
    snprintf(jit_name, sizeof(jit_name), "bench_jit__%s.espb", test.stem);
    *out_interp = find_module(interp_name);
    *out_jit = find_module(jit_name);
    return *out_interp && *out_jit;
}

bool call_standard(espb_handle_t handle, uint64_t expected, uint32_t *out_cycles)
{
    Value args[2] = {};
    args[0].u32 = kIterations;
    args[1].u32 = kSeed;
    Value output = {};
    const uint32_t start = esp_cpu_get_cycle_count();
    const EspbResult result = espb_call_function_sync(handle, "app_main", args, 2u, &output);
    const uint32_t cycles = esp_cpu_get_cycle_count() - start;
    if (result != ESPB_OK || V_U64(output) != expected) {
        return false;
    }
    if (out_cycles) {
        *out_cycles = cycles;
    }
    return true;
}

bool measure_native(const BenchCase &test, uint64_t *out_result, uint32_t *out_cycles)
{
    const uint64_t expected = test.native(kIterations, kSeed);
    if (test.native(kIterations, kSeed) != expected) {
        return false;
    }
    uint32_t samples[kSamples] = {};
    for (size_t i = 0; i < kSamples; ++i) {
        const uint32_t start = esp_cpu_get_cycle_count();
        const uint64_t actual = test.native(kIterations, kSeed);
        samples[i] = esp_cpu_get_cycle_count() - start;
        if (actual != expected) {
            return false;
        }
    }
    *out_result = expected;
    *out_cycles = median_cycles(samples);
    return true;
}

bool measure_standard(const EspbEmbeddedModule &module,
                      bool jit_mode,
                      uint64_t expected,
                      StandardMetrics *out)
{
    *out = StandardMetrics{};
    out->heap_before = esp_get_free_heap_size();

    espb_handle_t handle = nullptr;
    int64_t start_us = esp_timer_get_time();
    EspbResult status = espb_load_module(module.data, module.size, &handle);
    out->load_us = (uint64_t)(esp_timer_get_time() - start_us);
    if (status != ESPB_OK || !handle) {
        printf("[ESPB_AOT_BENCH] load_failed module=%s status=%d\n", module.name, (int)status);
        return false;
    }

    if (jit_mode) {
        start_us = esp_timer_get_time();
        status = espb_jit_precompile_selected_functions(handle->instance, nullptr);
        out->compile_us = (uint64_t)(esp_timer_get_time() - start_us);
        if (status != ESPB_OK) {
            printf("[ESPB_AOT_BENCH] jit_compile_failed module=%s status=%d\n", module.name, (int)status);
            espb_unload_module(handle);
            return false;
        }
    }

    uint32_t hot_count = 0;
    uint32_t compiled_count = 0;
    for (uint32_t i = 0; i < handle->module->num_functions; ++i) {
        EspbFunctionBody *body = &handle->module->function_bodies[i];
        if (body->header.flags & ESPB_FUNC_FLAG_HOT) {
            ++hot_count;
        }
        if (body->is_jit_compiled && body->jit_code) {
            ++compiled_count;
            out->code_bytes += body->jit_code_size;
            if (body->jit_compact_call_frame) {
                ++out->compact_count;
            }
        }
    }
    if ((jit_mode && (hot_count == 0u || compiled_count != hot_count || out->code_bytes == 0u)) ||
        (!jit_mode && (hot_count != 0u || compiled_count != 0u))) {
        printf("[ESPB_AOT_BENCH] mode_mismatch module=%s hot=%u compiled=%u bytes=%u\n",
               module.name, (unsigned)hot_count, (unsigned)compiled_count, (unsigned)out->code_bytes);
        espb_unload_module(handle);
        return false;
    }

    uint32_t warm_cycles = 0;
    if (!call_standard(handle, expected, &warm_cycles)) {
        printf("[ESPB_AOT_BENCH] warmup_mismatch module=%s\n", module.name);
        espb_unload_module(handle);
        return false;
    }
    out->first_call_cycles = warm_cycles;

    uint32_t samples[kSamples] = {};
    for (size_t i = 0; i < kSamples; ++i) {
        if (!call_standard(handle, expected, &samples[i])) {
            printf("[ESPB_AOT_BENCH] result_mismatch module=%s sample=%u\n",
                   module.name, (unsigned)i);
            espb_unload_module(handle);
            return false;
        }
    }
    out->cycles = median_cycles(samples);
    espb_unload_module(handle);
    out->heap_after_unload = esp_get_free_heap_size();
    return true;
}

bool make_aot_source(const BenchCase &test,
                     size_t index,
                     const EspbEmbeddedModule &jit,
                     EspbAotModuleSource *source,
                     EspbAotMemorySourceCtx *ctx)
{
    espb_aot_source_init_memory(source, ctx, kModuleIdBase | (uint32_t)index,
                                1u, jit.data, jit.size, 0u);
    return source->acquire != nullptr;
}

bool call_aot(EspbAotRuntimeModule *rt,
              uint32_t global_func_idx,
              uint64_t expected,
              uint32_t *out_cycles)
{
    Value args[2] = {};
    args[0].u32 = kIterations;
    args[1].u32 = kSeed;
    Value output = {};
    const uint32_t start = esp_cpu_get_cycle_count();
    const EspbResult status = espb_aot_runtime_module_call_index(rt, global_func_idx, args, 2u, &output);
    const uint32_t cycles = esp_cpu_get_cycle_count() - start;
    if (status != ESPB_OK || V_U64(output) != expected) {
        return false;
    }
    if (out_cycles) {
        *out_cycles = cycles;
    }
    return true;
}

bool read_aot_sizes(EspbAotRuntimeModule *rt, size_t index, AotMetrics *out)
{
    EspbAotCatalogEntry entry;
    if (espb_aot_store_find(kModuleIdBase | (uint32_t)index, &entry) != ESPB_OK ||
        !rt->aot_handle.mapped_base ||
        rt->aot_handle.mapped_size < sizeof(EspbAotModuleHeader)) {
        return false;
    }
    EspbAotModuleHeader header;
    memcpy(&header, rt->aot_handle.mapped_base, sizeof(header));
    if (header.magic != ESPB_AOT_MAGIC_MOD || header.code_size == 0u) {
        return false;
    }
    out->code_bytes = header.code_size;
    out->object_bytes = entry.total_size;
    out->flash_alloc_bytes = (uint32_t)espb_aot_store_flash_alloc_size(entry.total_size);
    out->data_offset = entry.data_offset;
    uint32_t compact_now = 0u;
    for (uint32_t f = 0; f < rt->module->num_functions; ++f) {
        const EspbFunctionBody &body = rt->module->function_bodies[f];
        if (body.is_jit_compiled && body.jit_code && body.jit_compact_call_frame) {
            ++compact_now;
        }
    }
    out->compact_count = compact_now;
    return true;
}

bool compile_aot_suite(uint64_t *out_compile_us,
                       uint32_t *out_code_bytes,
                       uint32_t *out_object_bytes,
                       uint32_t *out_flash_bytes)
{
    uint64_t compile_total = 0;
    uint32_t code_total = 0;
    uint32_t object_total = 0;
    uint32_t flash_total = 0;
    uint32_t passed = 0;

    printf("[ESPB_AOT_BENCH] compile_begin cases=%u iterations=%lu seed=0x%08lx\n",
           (unsigned)(sizeof(kCases) / sizeof(kCases[0])),
           (unsigned long)kIterations, (unsigned long)kSeed);

    EspbAotLoadOptions opts = espb_aot_default_load_options();
    opts.policy = ESPB_AOT_POLICY_AUTO;
    opts.allow_jit_fallback = false;
    opts.allow_interp_fallback = false;

    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        const BenchCase &test = kCases[i];
        const EspbEmbeddedModule *interp = nullptr;
        const EspbEmbeddedModule *jit = nullptr;
        if (!find_pair(test, &interp, &jit)) {
            printf("[ESPB_AOT_BENCH] missing_pair case=%s\n", test.name);
            return false;
        }
        (void)interp;

        EspbAotModuleSource source;
        EspbAotMemorySourceCtx source_ctx;
        if (!make_aot_source(test, i, *jit, &source, &source_ctx)) {
            return false;
        }

        EspbAotRuntimeModule rt = {};
        const int64_t t0 = esp_timer_get_time();
        const EspbResult status = espb_aot_load_or_compile(&source, &opts, &rt);
        const uint64_t compile_us = (uint64_t)(esp_timer_get_time() - t0);
        if (status != ESPB_OK || rt.exec_mode != ESPB_AOT_EXEC_XIP_COMPILED) {
            printf("[ESPB_AOT_BENCH] compile_failed case=%s status=%d mode=%d\n",
                   test.name, (int)status, (int)rt.exec_mode);
            espb_aot_runtime_module_unload(&rt);
            return false;
        }

        const uint64_t expected = test.native(kIterations, kSeed);
        uint32_t app_main_idx = 0u;
        if (espb_aot_runtime_module_resolve(&rt, "app_main", &app_main_idx) != ESPB_OK ||
            !call_aot(&rt, app_main_idx, expected, nullptr)) {
            printf("[ESPB_AOT_BENCH] compile_verify_failed case=%s\n", test.name);
            espb_aot_runtime_module_unload(&rt);
            return false;
        }

        AotMetrics metrics = {};
        if (!read_aot_sizes(&rt, i, &metrics)) {
            printf("[ESPB_AOT_BENCH] size_read_failed case=%s\n", test.name);
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
        printf("[ESPB_AOT_BENCH] compiled case=%s compile_us=%llu source_bytes=%u code_bytes=%u object_bytes=%u flash_alloc_bytes=%u data_offset=0x%08lx\n",
               test.name, (unsigned long long)compile_us,
               (unsigned)jit->size, (unsigned)metrics.code_bytes,
               (unsigned)metrics.object_bytes, (unsigned)metrics.flash_alloc_bytes,
               (unsigned long)metrics.data_offset);

        compile_total += compile_us;
        code_total += metrics.code_bytes;
        object_total += metrics.object_bytes;
        flash_total += metrics.flash_alloc_bytes;
        ++passed;
        espb_aot_runtime_module_unload(&rt);
    }

    *out_compile_us = compile_total;
    *out_code_bytes = code_total;
    *out_object_bytes = object_total;
    *out_flash_bytes = flash_total;

    uint32_t generation = 0;
    uint16_t catalog = 0;
    uint32_t count = 0;
    (void)espb_aot_store_get_info(&generation, &catalog, &count);
    printf("[ESPB_AOT_BENCH] compile_suite=%s passed=%u expected=%u compile_us_total=%llu code_bytes_total=%u object_bytes_total=%u flash_alloc_bytes_total=%u catalog_count=%u generation=%lu\n",
           (passed == 10u) ? "PASS" : "FAIL", (unsigned)passed, 10u,
           (unsigned long long)compile_total, (unsigned)code_total,
           (unsigned)object_total, (unsigned)flash_total, (unsigned)count,
           (unsigned long)generation);
    return passed == 10u && count == 10u;
}

bool measure_aot(const BenchCase &test,
                 size_t index,
                 const EspbEmbeddedModule &jit,
                 uint64_t expected,
                 AotMetrics *out)
{
    *out = AotMetrics{};
    EspbAotModuleSource source;
    EspbAotMemorySourceCtx source_ctx;
    if (!make_aot_source(test, index, jit, &source, &source_ctx)) {
        return false;
    }

    EspbAotLoadOptions opts = espb_aot_default_load_options();
    opts.policy = ESPB_AOT_POLICY_AUTO;
    opts.allow_jit_fallback = false;
    opts.allow_interp_fallback = false;

    EspbAotRuntimeModule rt = {};
    const int64_t t0 = esp_timer_get_time();
    const EspbResult status = espb_aot_load_or_compile(&source, &opts, &rt);
    out->load_us = (uint64_t)(esp_timer_get_time() - t0);
    if (status != ESPB_OK || rt.exec_mode != ESPB_AOT_EXEC_XIP_REUSED) {
        printf("[ESPB_AOT_BENCH] xip_reuse_failed case=%s status=%d mode=%d\n",
               test.name, (int)status, (int)rt.exec_mode);
        espb_aot_runtime_module_unload(&rt);
        return false;
    }

    if (!read_aot_sizes(&rt, index, out)) {
        espb_aot_runtime_module_unload(&rt);
        return false;
    }

    uint32_t app_main_idx = 0u;
    if (espb_aot_runtime_module_resolve(&rt, "app_main", &app_main_idx) != ESPB_OK) {
        printf("[ESPB_AOT_BENCH] aot_export_resolve_failed case=%s\n", test.name);
        espb_aot_runtime_module_unload(&rt);
        return false;
    }

    if (!call_aot(&rt, app_main_idx, expected, &out->first_call_cycles)) {
        printf("[ESPB_AOT_BENCH] aot_warmup_mismatch case=%s\n", test.name);
        espb_aot_runtime_module_unload(&rt);
        return false;
    }

    uint32_t samples[kSamples] = {};
    for (size_t i = 0; i < kSamples; ++i) {
        if (!call_aot(&rt, app_main_idx, expected, &samples[i])) {
            printf("[ESPB_AOT_BENCH] aot_result_mismatch case=%s sample=%u\n",
                   test.name, (unsigned)i);
            espb_aot_runtime_module_unload(&rt);
            return false;
        }
    }
    out->cycles = median_cycles(samples);
    espb_aot_runtime_module_unload(&rt);
    return true;
}


#if defined(CONFIG_IDF_TARGET_ESP32)
extern "C" const uint8_t aot_diag_probe_start[];
extern "C" const uint8_t aot_diag_probe_end[];
extern "C" const uint8_t aot_diag_sweep_prefix_start[];
extern "C" const uint8_t aot_diag_sweep_prefix_end[];
extern "C" const uint8_t aot_diag_sweep_nop_start[];
extern "C" const uint8_t aot_diag_sweep_nop_end[];
extern "C" const uint8_t aot_diag_sweep_suffix_start[];
extern "C" const uint8_t aot_diag_sweep_suffix_end[];
extern "C" const uint8_t aot_diag_l32r_loop[];
extern "C" const uint8_t aot_diag_call_loop[];
extern "C" const uint8_t aot_diag_got_memset_loop[];

using FetchProbeFn = uint32_t (*)(uint32_t);

struct ProbeTiming {
    uint32_t first_cycles = 0;
    uint32_t median_cycles = 0;
    uint32_t value = 0;
};

bool time_probe(FetchProbeFn fn, FetchProbeFn evict_fn, uint32_t iterations,
                ProbeTiming *out, uint32_t *out_evict_cycles)
{
    constexpr size_t kProbeSamples = 9u;
    /* Evict the probe from I-cache with a 48-KiB XIP sweep, then time the
       first call and nine warm calls in one interrupt-free window. */
    uint32_t ps_save = 0u;
    __asm__ __volatile__("rsil %0, 15" : "=r"(ps_save) :: "memory");

    uint32_t start = esp_cpu_get_cycle_count();
    const uint32_t evict_value = evict_fn(1u);
    const uint32_t evict_cycles = esp_cpu_get_cycle_count() - start;
    if (out_evict_cycles) *out_evict_cycles = evict_cycles;
    if (evict_value != 1u) {
        __asm__ __volatile__("wsr %0, ps" :: "r"(ps_save) : "memory");
        __asm__ __volatile__("rsync" ::: "memory");
        return false;
    }

    start = esp_cpu_get_cycle_count();
    out->value = fn(iterations);
    out->first_cycles = esp_cpu_get_cycle_count() - start;

    uint32_t samples[kProbeSamples] = {};
    for (size_t i = 0; i < kProbeSamples; ++i) {
        start = esp_cpu_get_cycle_count();
        const uint32_t v = fn(iterations);
        samples[i] = esp_cpu_get_cycle_count() - start;
        if (v != out->value) {
            __asm__ __volatile__("wsr %0, ps" :: "r"(ps_save) : "memory");
            __asm__ __volatile__("rsync" ::: "memory");
            return false;
        }
    }
    __asm__ __volatile__("wsr %0, ps" :: "r"(ps_save) : "memory");
    __asm__ __volatile__("rsync" ::: "memory");

    for (size_t i = 1; i < kProbeSamples; ++i) {
        const uint32_t v = samples[i];
        size_t j = i;
        while (j > 0u && samples[j - 1u] > v) {
            samples[j] = samples[j - 1u];
            --j;
        }
        samples[j] = v;
    }
    out->median_cycles = samples[kProbeSamples / 2u];
    return true;
}

bool run_xtensa_fetch_diagnostics()
{
    constexpr size_t kSweepSize = 48u * 1024u;
    constexpr size_t kSweepChunkBytes = 4096u;
    const size_t stub_size = (size_t)(aot_diag_probe_end - aot_diag_probe_start);
    const size_t prefix_size = (size_t)(aot_diag_sweep_prefix_end - aot_diag_sweep_prefix_start);
    const size_t nop_size = (size_t)(aot_diag_sweep_nop_end - aot_diag_sweep_nop_start);
    const size_t suffix_size = (size_t)(aot_diag_sweep_suffix_end - aot_diag_sweep_suffix_start);
    const size_t sweep_off = (stub_size + 3u) & ~(size_t)3u;
    const size_t sweep_size = kSweepSize;
    const size_t image_size = sweep_off + sweep_size;
    if (stub_size == 0u || stub_size > 4096u || (stub_size & 3u) != 0u ||
        prefix_size == 0u || nop_size != 2u || suffix_size == 0u ||
        (prefix_size & 1u) != 0u || (suffix_size & 1u) != 0u ||
        sweep_size < prefix_size + suffix_size ||
        ((sweep_size - prefix_size - suffix_size) % nop_size) != 0u ||
        (sweep_size % kSweepChunkBytes) != 0u ||
        image_size > ESPB_AOT_MMU_PAGE_SIZE) {
        printf("[ESPB_AOT_FETCH] invalid_image stub=%u image=%u prefix=%u nop=%u suffix=%u\n",
               (unsigned)stub_size, (unsigned)image_size, (unsigned)prefix_size,
               (unsigned)nop_size, (unsigned)suffix_size);
        return false;
    }
    /* IRAM executable copy: same memory class as RAM JIT. */
    uint8_t *iram_copy = (uint8_t *)heap_caps_malloc(
        stub_size, MALLOC_CAP_EXEC | MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT);
    if (!iram_copy) {
        printf("[ESPB_AOT_FETCH] iram_alloc_failed size=%u\n", (unsigned)stub_size);
        return false;
    }
    memcpy(iram_copy, aot_diag_probe_start, stub_size);
    __asm__ __volatile__("memw" ::: "memory");

    /* Scratch 64-KiB page at the tail of unused espb_modules partition for this test app. */
    const esp_partition_t *scratch_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "espb_modules");
    const uint32_t scratch_off = scratch_part ? (scratch_part->size - ESPB_AOT_MMU_PAGE_SIZE) : 0u;
    bool io_ok = (scratch_part && (scratch_off % ESPB_AOT_MMU_PAGE_SIZE) == 0u);
    uint8_t *sweep_chunk = (uint8_t *)heap_caps_malloc(kSweepChunkBytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (!sweep_chunk) io_ok = false;
    if (io_ok) {
        /* The complete final 64-KiB MMU page is reserved for this diagnostic image. */
        io_ok = (esp_partition_erase_range(scratch_part, scratch_off, ESPB_AOT_MMU_PAGE_SIZE) == ESP_OK &&
                 esp_partition_write(scratch_part, scratch_off, aot_diag_probe_start, stub_size) == ESP_OK);
    }
    const uint8_t *sweep_prefix = aot_diag_sweep_prefix_start;
    const uint8_t *sweep_nop = aot_diag_sweep_nop_start;
    const uint8_t *sweep_suffix = aot_diag_sweep_suffix_start;
    for (size_t written = 0u; io_ok && written < sweep_size; written += kSweepChunkBytes) {
        for (size_t i = 0u; i < kSweepChunkBytes; i += 2u) {
            const size_t pos = written + i;
            const uint8_t *src;
            size_t src_off;
            if (pos < prefix_size) {
                src = sweep_prefix;
                src_off = pos;
            } else if (pos < sweep_size - suffix_size) {
                src = sweep_nop;
                src_off = (pos - prefix_size) % nop_size;
            } else {
                src = sweep_suffix;
                src_off = pos - (sweep_size - suffix_size);
            }
            sweep_chunk[i] = src[src_off];
            sweep_chunk[i + 1u] = src[src_off + 1u];
        }
        if (esp_partition_write(scratch_part, scratch_off + sweep_off + written,
                                sweep_chunk, kSweepChunkBytes) != ESP_OK) {
            io_ok = false;
        }
    }
    if (sweep_chunk) heap_caps_free(sweep_chunk);
    const void *map_ptr = nullptr;
    esp_partition_mmap_handle_t mmap_handle = 0;
    if (io_ok) {
        io_ok = (esp_partition_mmap(scratch_part, scratch_off, ESPB_AOT_MMU_PAGE_SIZE,
                                   ESP_PARTITION_MMAP_INST, &map_ptr, &mmap_handle) == ESP_OK && map_ptr);
    }
    if (!io_ok) {
        printf("[ESPB_AOT_FETCH] scratch_map_failed ok=%d\n", (int)io_ok);
        if (iram_copy) heap_caps_free(iram_copy);
        return false;
    }

    const size_t off_l32r = (size_t)(aot_diag_l32r_loop - aot_diag_probe_start);
    const size_t off_call = (size_t)(aot_diag_call_loop - aot_diag_probe_start);
    const size_t off_got = (size_t)(aot_diag_got_memset_loop - aot_diag_probe_start);
    const uint8_t *xip_base = (const uint8_t *)map_ptr;
    FetchProbeFn sweep_fn = (FetchProbeFn)(xip_base + sweep_off);
    printf("[ESPB_AOT_FETCH] regions iram_copy=%p xip_base=%p stub_bytes=%u image_bytes=%u sweep_off=%u\n",
           (void *)iram_copy, (void *)xip_base, (unsigned)stub_size,
           (unsigned)image_size, (unsigned)sweep_off);

    struct ProbeRow { const char *name; size_t off; uint32_t iters; };
    const ProbeRow rows[] = {
        {"l32r_loop128", off_l32r, 128u},
        {"l32r_once", off_l32r, 1u},
        {"call9_loop256", off_call, 256u},
        {"call9_once", off_call, 1u},
        {"got_memset_loop256", off_got, 256u},
        {"got_memset_once", off_got, 1u},
    };

    bool all_ok = true;
    for (const ProbeRow &r : rows) {
        FetchProbeFn ram_fn = (FetchProbeFn)(iram_copy + r.off);
        FetchProbeFn xip_fn = (FetchProbeFn)(xip_base + r.off);
        ProbeTiming ram = {}, xip = {};
        uint32_t ram_evict_cycles = 0u;
        uint32_t xip_evict_cycles = 0u;
        const bool rok = time_probe(ram_fn, sweep_fn, r.iters, &ram, &ram_evict_cycles);
        const bool xok = time_probe(xip_fn, sweep_fn, r.iters, &xip, &xip_evict_cycles);
        const bool match = (ram.value == xip.value);
        const int32_t med_diff = (int32_t)xip.median_cycles - (int32_t)ram.median_cycles;
        const int32_t first_diff = (int32_t)xip.first_cycles - (int32_t)ram.first_cycles;
        const uint32_t ratio_x100 = ram.median_cycles
            ? (uint32_t)(((uint64_t)xip.median_cycles * 100u) / ram.median_cycles) : 0u;
        printf("[ESPB_AOT_FETCH] case=%s iters=%u sweep_iram=%u sweep_xip=%u iram_evict_first=%u xip_evict_first=%u iram_warm_med=%u xip_warm_med=%u warm_diff=%d evict_first_diff=%d xip_over_iram_warm_x100=%u value=0x%08lx ok=%d\n",
               r.name, (unsigned)r.iters, (unsigned)ram_evict_cycles, (unsigned)xip_evict_cycles,
               (unsigned)ram.first_cycles, (unsigned)xip.first_cycles,
               (unsigned)ram.median_cycles, (unsigned)xip.median_cycles,
               (int)med_diff, (int)first_diff, (unsigned)ratio_x100, (unsigned long)ram.value,
               (int)(rok && xok && match));
        all_ok = all_ok && rok && xok && match;
    }

    esp_partition_munmap(mmap_handle);
    heap_caps_free(iram_copy);
    const bool heap_ok = heap_caps_check_integrity_all(true);
    printf("[ESPB_AOT_FETCH] summary=%s heap_ok=%d stub_bytes=%u image_bytes=%u icache_sweep_bytes=%u\n",
           (all_ok && heap_ok) ? "PASS" : "FAIL", (int)heap_ok, (unsigned)stub_size,
           (unsigned)image_size, (unsigned)(image_size - sweep_off));
    return all_ok && heap_ok;
}
#else
bool run_xtensa_fetch_diagnostics()
{
    return true;
}
#endif

bool run_xip_benchmark_suite(void)
{
    bool all_passed = true;
    uint32_t passed = 0;
    uint64_t xip_load_us_total = 0;
    uint32_t jit_code_total = 0;
    uint32_t aot_code_total = 0;
    uint32_t aot_object_total = 0;
    uint32_t aot_flash_total = 0;
    uint32_t source_total = 0;

    printf("[ESPB_AOT_BENCH] suite_begin cases=10 iterations=%u samples=%u seed=0x%08lx\n",
           (unsigned)kIterations, (unsigned)kSamples, (unsigned long)kSeed);

    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        const BenchCase &test = kCases[i];
        const EspbEmbeddedModule *interp = nullptr;
        const EspbEmbeddedModule *jit = nullptr;
        if (!find_pair(test, &interp, &jit)) {
            printf("[ESPB_AOT_BENCH] missing_pair case=%s\n", test.name);
            all_passed = false;
            continue;
        }

        uint64_t expected = 0;
        uint32_t native_cycles = 0;
        if (!measure_native(test, &expected, &native_cycles)) {
            printf("[ESPB_AOT_BENCH] native_failed case=%s\n", test.name);
            all_passed = false;
            continue;
        }

        StandardMetrics interp_metrics = {};
        StandardMetrics jit_metrics = {};
        AotMetrics aot_metrics = {};
        const bool interp_ok = measure_standard(*interp, false, expected, &interp_metrics);
        const bool jit_ok = measure_standard(*jit, true, expected, &jit_metrics);
        const bool aot_ok = measure_aot(test, i, *jit, expected, &aot_metrics);

        if (!interp_ok || !jit_ok || !aot_ok) {
            printf("[ESPB_AOT_BENCH] case=%s result=FAIL expected=0x%016llx interp=%d jit=%d aot=%d\n",
                   test.name, (unsigned long long)expected,
                   (int)interp_ok, (int)jit_ok, (int)aot_ok);
            all_passed = false;
            continue;
        }

        const bool compact_parity = (jit_metrics.compact_count == aot_metrics.compact_count);
        if (!compact_parity || aot_metrics.flash_alloc_bytes == 0u ||
            (aot_metrics.flash_alloc_bytes % ESPB_AOT_STORE_ALLOC_ALIGN) != 0u) {
            printf("[ESPB_AOT_BENCH] metadata_mismatch case=%s jit_compact=%u aot_compact=%u flash_alloc=%u\n",
                   test.name, (unsigned)jit_metrics.compact_count,
                   (unsigned)aot_metrics.compact_count, (unsigned)aot_metrics.flash_alloc_bytes);
            return false;
        }
        printf("[ESPB_AOT_BENCH] case=%s result=PASS value=0x%016llx native_cycles=%u interpreter_cycles=%u jit_cycles=%u aot_cycles=%u aot_first_call_cycles=%u interpreter_load_us=%llu jit_load_us=%llu jit_compile_us=%llu aot_xip_load_us=%llu jit_code_bytes=%u aot_code_bytes=%u aot_object_bytes=%u aot_flash_alloc_bytes=%u source_bytes=%u compact_jit=%u compact_aot=%u\n",
               test.name, (unsigned long long)expected,
               (unsigned)native_cycles, (unsigned)interp_metrics.cycles,
               (unsigned)jit_metrics.cycles, (unsigned)aot_metrics.cycles,
               (unsigned)aot_metrics.first_call_cycles,
               (unsigned long long)interp_metrics.load_us,
               (unsigned long long)jit_metrics.load_us,
               (unsigned long long)jit_metrics.compile_us,
               (unsigned long long)aot_metrics.load_us,
               (unsigned)jit_metrics.code_bytes, (unsigned)aot_metrics.code_bytes,
               (unsigned)aot_metrics.object_bytes, (unsigned)aot_metrics.flash_alloc_bytes,
               (unsigned)jit->size, (unsigned)jit_metrics.compact_count,
               (unsigned)aot_metrics.compact_count);

        xip_load_us_total += aot_metrics.load_us;
        jit_code_total += (uint32_t)jit_metrics.code_bytes;
        aot_code_total += aot_metrics.code_bytes;
        aot_object_total += aot_metrics.object_bytes;
        aot_flash_total += aot_metrics.flash_alloc_bytes;
        source_total += (uint32_t)jit->size;
        ++passed;
    }

    const bool flash_packing_ok = (aot_flash_total > 0u &&
                                   aot_flash_total < ESPB_AOT_MMU_PAGE_SIZE &&
                                   aot_flash_total >= 10u * ESPB_AOT_STORE_ALLOC_ALIGN);
    all_passed = all_passed && flash_packing_ok;
    printf("[ESPB_AOT_BENCH] flash_packing=%s alloc_bytes_total=%u budget_lt=%u\n",
           flash_packing_ok ? "PASS" : "FAIL", (unsigned)aot_flash_total,
           (unsigned)ESPB_AOT_MMU_PAGE_SIZE);
    printf("[ESPB_AOT_BENCH] suite=%s passed=%u expected=10 xip_load_us_total=%llu source_bytes_total=%u jit_code_bytes_total=%u aot_code_bytes_total=%u aot_object_bytes_total=%u aot_flash_alloc_bytes_total=%u\n",
           (all_passed && passed == 10u) ? "PASS" : "FAIL",
           (unsigned)passed, (unsigned long long)xip_load_us_total,
           (unsigned)source_total, (unsigned)jit_code_total,
           (unsigned)aot_code_total, (unsigned)aot_object_total,
           (unsigned)aot_flash_total);
    return all_passed && passed == 10u;
}

} // namespace

extern "C" void app_main(void)
{
    printf("\n[ESPB_AOT_BENCH] firmware_boot target=%s cpu_mhz=%u cases=10\n",
#if defined(CONFIG_IDF_TARGET_ESP32)
           "esp32_xtensa",
           (unsigned)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
           "esp32c3_riscv",
           (unsigned)CONFIG_ESP32C3_DEFAULT_CPU_FREQ_MHZ
#else
           "unsupported", 0u
#endif
    );

    if (espb_aot_got_init() != ESPB_OK) {
        printf("[ESPB_AOT_BENCH] got_init_failed\n[ESPB_AOT_BENCH] RESULT=FAIL\n");
        return;
    }

    if (s_boot_magic != kBootMagic || s_boot_stage != 2u) {
        const esp_partition_t *part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(ESPB_AOT_PARTITION_SUBTYPE), ESPB_AOT_PARTITION_LABEL);
        if (!part || esp_partition_erase_range(part, 0u, part->size) != ESP_OK) {
            printf("[ESPB_AOT_BENCH] test_partition_erase_failed\n[ESPB_AOT_BENCH] RESULT=FAIL\n");
            return;
        }
        if (espb_aot_store_init(ESPB_AOT_PARTITION_LABEL) != ESPB_OK) {
            printf("[ESPB_AOT_BENCH] store_init_failed_after_erase\n[ESPB_AOT_BENCH] RESULT=FAIL\n");
            return;
        }

        uint64_t compile_us = 0;
        uint32_t code_bytes = 0, object_bytes = 0, flash_bytes = 0;
        if (!compile_aot_suite(&compile_us, &code_bytes, &object_bytes, &flash_bytes)) {
            printf("[ESPB_AOT_BENCH] RESULT=FAIL\n");
            return;
        }

        s_boot_magic = kBootMagic;
        s_boot_stage = 2u;
        printf("[ESPB_AOT_BENCH] compile_complete rebooting=1 compile_us_total=%llu code_bytes_total=%u object_bytes_total=%u flash_alloc_bytes_total=%u\n",
               (unsigned long long)compile_us, (unsigned)code_bytes,
               (unsigned)object_bytes, (unsigned)flash_bytes);
        fflush(stdout);
        esp_restart();
        return;
    }

    if (espb_aot_store_init(ESPB_AOT_PARTITION_LABEL) != ESPB_OK) {
        printf("[ESPB_AOT_BENCH] store_init_failed_on_reuse\n[ESPB_AOT_BENCH] RESULT=FAIL\n");
        return;
    }

    uint32_t generation = 0;
    uint16_t catalog = 0;
    uint32_t count = 0;
    (void)espb_aot_store_get_info(&generation, &catalog, &count);
    printf("[ESPB_AOT_BENCH] boot_phase=XIP_REUSE catalog_count=%u generation=%lu got_base=0x%08lx\n",
           (unsigned)count, (unsigned long)generation,
           (unsigned long)ESPB_AOT_GOT_BASE);

    const bool passed = run_xip_benchmark_suite();
    const bool fetch_ok = run_xtensa_fetch_diagnostics();
    const bool heap_ok = heap_caps_check_integrity_all(true);
    const bool all_ok = passed && fetch_ok && heap_ok;
    printf("[ESPB_AOT_BENCH] heap_ok=%u\n", (unsigned)heap_ok);
    printf("[ESPB_AOT_BENCH] RESULT=%s\n", all_ok ? "PASS" : "FAIL");
}

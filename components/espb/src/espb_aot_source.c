/*
 * espb component - Storage-agnostic .espb source adapters and unified
 * compile / XIP-reuse / recompile / fallback loader.
 * Compiled only when CONFIG_ESPB_ENABLE_AOT=y (zero overhead otherwise).
 */

#include "espb_aot.h"

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT

#include "esp_log.h"
#include "espb_interpreter.h"
#include "espb_jit.h"
#include "espb_jit_dispatcher.h"
#include "espb_jit_precompile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "espb_aot_source";

/* ---------- Memory / ROM / Network Buffer Source ---------- */

static EspbResult mem_probe(void *ctx, EspbAotSourceMeta *out_meta) {
    const EspbAotMemorySourceCtx *c = (const EspbAotMemorySourceCtx *)ctx;
    if (!c || !c->data || c->size == 0u || !out_meta) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    out_meta->module_id = c->module_id;
    out_meta->module_version = c->module_version;
    out_meta->source_crc32 = (c->source_crc32 != 0u)
        ? c->source_crc32
        : espb_aot_calc_bytes_crc32(c->data, c->size);
    out_meta->source_size = c->size;
    return ESPB_OK;
}

static EspbResult mem_acquire(void *ctx,
                              const uint8_t **out_data,
                              size_t *out_size,
                              EspbAotSourceMeta *out_meta) {
    const EspbAotMemorySourceCtx *c = (const EspbAotMemorySourceCtx *)ctx;
    if (!c || !c->data || c->size == 0u || !out_data || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    *out_data = c->data;
    *out_size = c->size;
    if (out_meta) {
        out_meta->module_id = c->module_id;
        out_meta->module_version = c->module_version;
        out_meta->source_crc32 = (c->source_crc32 != 0u)
            ? c->source_crc32
            : espb_aot_calc_bytes_crc32(c->data, c->size);
        out_meta->source_size = c->size;
    }
    return ESPB_OK;
}

void espb_aot_source_init_memory(EspbAotModuleSource *out_source,
                                 EspbAotMemorySourceCtx *ctx,
                                 uint32_t module_id,
                                 uint32_t module_version,
                                 const uint8_t *data,
                                 size_t size,
                                 uint32_t source_crc32) {
    if (!out_source || !ctx) {
        return;
    }
    memset(out_source, 0, sizeof(*out_source));
    memset(ctx, 0, sizeof(*ctx));
    ctx->module_id = module_id;
    ctx->module_version = module_version;
    ctx->data = data;
    ctx->size = size;
    ctx->source_crc32 = source_crc32;
    out_source->ctx = ctx;
    out_source->probe = mem_probe;
    out_source->acquire = mem_acquire;
    out_source->release = NULL;
}

/* ---------- Generic POSIX VFS File Source (LittleFS / SPIFFS / FATFS / Host) ---------- */

static EspbResult file_probe(void *ctx, EspbAotSourceMeta *out_meta) {
    const EspbAotFileSourceCtx *c = (const EspbAotFileSourceCtx *)ctx;
    if (!c || !c->path || !c->path[0] || !out_meta) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    struct stat st;
    if (stat(c->path, &st) != 0 || st.st_size <= 0) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    out_meta->module_id = c->module_id;
    out_meta->module_version = c->module_version;
    out_meta->source_crc32 = c->source_crc32;
    out_meta->source_size = (size_t)st.st_size;
    return ESPB_OK;
}

static EspbResult file_acquire(void *ctx,
                               const uint8_t **out_data,
                               size_t *out_size,
                               EspbAotSourceMeta *out_meta) {
    const EspbAotFileSourceCtx *c = (const EspbAotFileSourceCtx *)ctx;
    if (!c || !c->path || !c->path[0] || !out_data || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    FILE *f = fopen(c->path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open module file '%s'", c->path);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    long fsz = ftell(f);
    if (fsz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESPB_ERR_VALIDATION_FAILED;
    }
    const size_t sz = (size_t)fsz;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        fclose(f);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    const size_t nread = fread(buf, 1u, sz, f);
    fclose(f);
    if (nread != sz) {
        free(buf);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    *out_data = buf;
    *out_size = sz;
    if (out_meta) {
        out_meta->module_id = c->module_id;
        out_meta->module_version = c->module_version;
        out_meta->source_crc32 = (c->source_crc32 != 0u)
            ? c->source_crc32
            : espb_aot_calc_bytes_crc32(buf, sz);
        out_meta->source_size = sz;
    }
    return ESPB_OK;
}

static void heap_release(void *ctx, const uint8_t *data, size_t size) {
    (void)ctx;
    (void)size;
    free((void *)(uintptr_t)data);
}

void espb_aot_source_init_file(EspbAotModuleSource *out_source,
                               EspbAotFileSourceCtx *ctx,
                               uint32_t module_id,
                               uint32_t module_version,
                               const char *vfs_path) {
    if (!out_source || !ctx) {
        return;
    }
    memset(out_source, 0, sizeof(*out_source));
    memset(ctx, 0, sizeof(*ctx));
    ctx->module_id = module_id;
    ctx->module_version = module_version;
    ctx->path = vfs_path;
    out_source->ctx = ctx;
    out_source->probe = file_probe;
    out_source->acquire = file_acquire;
    out_source->release = heap_release;
}

/* ---------- Raw Flash Partition Source (filesystem-free) ---------- */

static EspbResult part_probe(void *ctx, EspbAotSourceMeta *out_meta) {
    const EspbAotPartitionSourceCtx *c = (const EspbAotPartitionSourceCtx *)ctx;
    if (!c || !c->partition || c->size == 0u ||
        c->offset > c->partition->size ||
        c->size > c->partition->size - c->offset || !out_meta) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    out_meta->module_id = c->module_id;
    out_meta->module_version = c->module_version;
    out_meta->source_crc32 = c->source_crc32;
    out_meta->source_size = c->size;
    return ESPB_OK;
}

static EspbResult part_acquire(void *ctx,
                               const uint8_t **out_data,
                               size_t *out_size,
                               EspbAotSourceMeta *out_meta) {
    const EspbAotPartitionSourceCtx *c = (const EspbAotPartitionSourceCtx *)ctx;
    if (!c || !c->partition || c->size == 0u ||
        c->offset > c->partition->size ||
        c->size > c->partition->size - c->offset ||
        !out_data || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    uint8_t *buf = (uint8_t *)malloc(c->size);
    if (!buf) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    if (esp_partition_read(c->partition, c->offset, buf, c->size) != ESP_OK) {
        free(buf);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    *out_data = buf;
    *out_size = c->size;
    if (out_meta) {
        out_meta->module_id = c->module_id;
        out_meta->module_version = c->module_version;
        out_meta->source_crc32 = (c->source_crc32 != 0u)
            ? c->source_crc32
            : espb_aot_calc_bytes_crc32(buf, c->size);
        out_meta->source_size = c->size;
    }
    return ESPB_OK;
}

void espb_aot_source_init_partition(EspbAotModuleSource *out_source,
                                    EspbAotPartitionSourceCtx *ctx,
                                    uint32_t module_id,
                                    uint32_t module_version,
                                    const esp_partition_t *partition,
                                    size_t offset,
                                    size_t size) {
    if (!out_source || !ctx) {
        return;
    }
    memset(out_source, 0, sizeof(*out_source));
    memset(ctx, 0, sizeof(*ctx));
    ctx->module_id = module_id;
    ctx->module_version = module_version;
    ctx->partition = partition;
    ctx->offset = offset;
    ctx->size = size;
    out_source->ctx = ctx;
    out_source->probe = part_probe;
    out_source->acquire = part_acquire;
    out_source->release = heap_release;
}

/* ---------- Zero-Copy EspbBlobStore Source (espb_src MMAP_DATA) ---------- */

static EspbResult blob_store_probe(void *ctx, EspbAotSourceMeta *out_meta) {
    const EspbAotBlobStoreSourceCtx *c = (const EspbAotBlobStoreSourceCtx *)ctx;
    if (!c || !c->store || !out_meta) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    EspbBlobCatalogEntry entry;
    const EspbResult res = espb_blob_store_find(c->store, c->module_id, &entry);
    if (res != ESPB_OK) {
        return res;
    }
    if (c->module_version != 0u && entry.version != c->module_version) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    out_meta->module_id = entry.id;
    out_meta->module_version = (c->module_version != 0u) ? c->module_version : entry.version;
    out_meta->source_crc32 = entry.mod_crc32;
    out_meta->source_size = entry.total_size;
    return ESPB_OK;
}

static EspbResult blob_store_acquire(void *ctx,
                                     const uint8_t **out_data,
                                     size_t *out_size,
                                     EspbAotSourceMeta *out_meta) {
    EspbAotBlobStoreSourceCtx *c = (EspbAotBlobStoreSourceCtx *)ctx;
    if (!c || !c->store || !out_data || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    EspbBlobCatalogEntry entry;
    EspbResult res = espb_blob_store_find(c->store, c->module_id, &entry);
    if (res != ESPB_OK) {
        return res;
    }
    if (c->module_version != 0u && entry.version != c->module_version) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    res = espb_blob_store_map_entry(c->store, &entry, &c->map);
    if (res != ESPB_OK || !c->map.is_mapped || !c->map.mapped_base) {
        return (res != ESPB_OK) ? res : ESPB_ERR_MEMORY_ALLOC;
    }
    *out_data = c->map.mapped_base;
    *out_size = c->map.mapped_size;
    if (out_meta) {
        out_meta->module_id = entry.id;
        out_meta->module_version = (c->module_version != 0u) ? c->module_version : entry.version;
        out_meta->source_crc32 = entry.mod_crc32;
        out_meta->source_size = entry.total_size;
    }
    return ESPB_OK;
}

static void blob_store_release(void *ctx, const uint8_t *data, size_t size) {
    (void)data;
    (void)size;
    EspbAotBlobStoreSourceCtx *c = (EspbAotBlobStoreSourceCtx *)ctx;
    if (!c || !c->store || !c->map.is_mapped) {
        return;
    }
    espb_blob_store_unmap(c->store, &c->map);
}

void espb_aot_source_init_blob_store(EspbAotModuleSource *out_source,
                                     EspbAotBlobStoreSourceCtx *ctx,
                                     EspbBlobStore *store,
                                     uint32_t module_id,
                                     uint32_t module_version) {
    if (!out_source || !ctx) {
        return;
    }
    memset(out_source, 0, sizeof(*out_source));
    memset(ctx, 0, sizeof(*ctx));
    ctx->store = store;
    ctx->module_id = module_id;
    ctx->module_version = module_version;
    ctx->map.page_map_slot = -1;
    out_source->ctx = ctx;
    out_source->probe = blob_store_probe;
    out_source->acquire = blob_store_acquire;
    out_source->release = blob_store_release;
}

/* ---------- Unified Lifecycle Loader ---------- */

EspbAotLoadOptions espb_aot_default_load_options(void) {
    EspbAotLoadOptions opts;
    opts.policy = ESPB_AOT_POLICY_AUTO;
    opts.check_source_crc = true;
    opts.allow_jit_fallback = true;
#if CONFIG_ESPB_INTERPRETER_ENABLED
    opts.allow_interp_fallback = true;
#else
    opts.allow_interp_fallback = false;
#endif
    return opts;
}

static uint32_t count_jit_compiled_funcs(const EspbModule *mod) {
    if (!mod || !mod->function_bodies) {
        return 0u;
    }
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < mod->num_functions; ++i) {
        if (mod->function_bodies[i].is_jit_compiled) {
            ++cnt;
        }
    }
    return cnt;
}

static void clear_jit_bindings_for_interp(EspbInstance *inst) {
    if (!inst) {
        return;
    }
    if (inst->module && inst->module->function_bodies) {
        for (uint32_t i = 0; i < inst->module->num_functions; ++i) {
            EspbFunctionBody *b = &inst->module->function_bodies[i];
            if (inst->jit_cache && b->is_jit_compiled) {
                espb_jit_cache_remove(inst->jit_cache, i + inst->module->num_imported_funcs);
            }
            b->jit_code = NULL;
            b->jit_code_internal = NULL;
            b->jit_code_size = 0u;
            b->is_jit_compiled = false;
        }
    }
    inst->jit_hot_function_count = 0u;
}

EspbResult espb_aot_load_or_compile(const EspbAotModuleSource *source,
                                    const EspbAotLoadOptions *opts,
                                    EspbAotRuntimeModule *out_mod) {
    if (!source || !source->acquire || !out_mod) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (!espb_aot_got_is_initialized()) {
        return ESPB_ERR_INVALID_STATE;
    }
    memset(out_mod, 0, sizeof(*out_mod));
    const EspbAotLoadOptions o = opts ? *opts : espb_aot_default_load_options();

    const uint8_t *src_data = NULL;
    size_t src_size = 0u;
    EspbAotSourceMeta meta;
    memset(&meta, 0, sizeof(meta));
    EspbResult res = source->acquire(source->ctx, &src_data, &src_size, &meta);
    if (res != ESPB_OK || !src_data || src_size == 0u) {
        if (source->release && src_data) {
            source->release(source->ctx, src_data, src_size);
        }
        return (res != ESPB_OK) ? res : ESPB_ERR_PARSE_ERROR;
    }
    const uint32_t source_crc32 = (meta.source_crc32 != 0u)
        ? meta.source_crc32
        : espb_aot_calc_bytes_crc32(src_data, src_size);

    EspbModule *mod = NULL;
    res = espb_parse_module(&mod, src_data, src_size);
    if (res != ESPB_OK || !mod) {
        if (source->release) {
            source->release(source->ctx, src_data, src_size);
        }
        return (res != ESPB_OK) ? res : ESPB_ERR_PARSE_ERROR;
    }

    EspbAotCatalogEntry existing;
    const bool had_existing = (espb_aot_store_find(meta.module_id, &existing) == ESPB_OK);
    const uint32_t expected_src_crc = o.check_source_crc ? source_crc32 : 0u;

    /* Suppress default IRAM JIT precompilation during espb_instantiate() so we
     * either reuse XIP directly or compile straight to AOT without wasting IRAM. */
    if (o.policy != ESPB_AOT_POLICY_FORCE_RECOMPILE) {
        espb_aot_set_preload_module_ex(
            meta.module_id, meta.module_version, expected_src_crc, &out_mod->aot_handle);
    }
    espb_aot_set_jit_precompile_suppressed(true);

    EspbInstance *inst = NULL;
    res = espb_instantiate(&inst, mod);

    espb_aot_set_jit_precompile_suppressed(false);
    espb_aot_set_preload_module_ex(0u, 0u, 0u, NULL);

    if (res != ESPB_OK || !inst) {
        espb_free_module(mod);
        if (source->release) {
            source->release(source->ctx, src_data, src_size);
        }
        memset(out_mod, 0, sizeof(*out_mod));
        return (res != ESPB_OK) ? res : ESPB_ERR_RUNTIME_ERROR;
    }

    if (out_mod->aot_handle.is_mapped) {
        out_mod->module = mod;
        out_mod->instance = inst;
        out_mod->source = *source;
        out_mod->src_data = src_data;
        out_mod->src_size = src_size;
        out_mod->module_id = meta.module_id;
        out_mod->module_version = out_mod->aot_handle.module_version;
        out_mod->source_crc32 = source_crc32;
        out_mod->exec_mode = ESPB_AOT_EXEC_XIP_REUSED;
        out_mod->stale_replaced = false;
        return ESPB_OK;
    }

    EspbResult final_err = ESPB_ERR_SECTION_NOT_FOUND;

    if (o.policy != ESPB_AOT_POLICY_XIP_ONLY) {
        const EspbResult cr = espb_aot_compile_module_ex(
            inst, meta.module_id, meta.module_version, source_crc32);
        if (cr == ESPB_OK) {
            const EspbResult xr = espb_aot_load_module_xip_ex(
                inst, meta.module_id, meta.module_version, expected_src_crc, &out_mod->aot_handle);
            if (xr == ESPB_OK && out_mod->aot_handle.is_mapped) {
                out_mod->module = mod;
                out_mod->instance = inst;
                out_mod->source = *source;
                out_mod->src_data = src_data;
                out_mod->src_size = src_size;
                out_mod->module_id = meta.module_id;
                out_mod->module_version = out_mod->aot_handle.module_version;
                out_mod->source_crc32 = source_crc32;
                out_mod->exec_mode = ESPB_AOT_EXEC_XIP_COMPILED;
                out_mod->stale_replaced = had_existing;
                return ESPB_OK;
            }
            final_err = (xr != ESPB_OK) ? xr : ESPB_ERR_RUNTIME_ERROR;
        } else {
            final_err = cr;
            ESP_LOGW(TAG, "AOT compile failed for 0x%08lx (err=%d); evaluating fallback",
                     (unsigned long)meta.module_id, (int)cr);
        }
    }

    /* Fallback path: RAM/IRAM JIT or interpreter when enabled and permitted. */
    if (o.allow_jit_fallback) {
        const EspbResult jr = espb_jit_precompile_selected_functions(inst, NULL);
        const uint32_t jit_cnt = count_jit_compiled_funcs(mod);
        if (jr == ESPB_OK && jit_cnt > 0u) {
            out_mod->module = mod;
            out_mod->instance = inst;
            out_mod->source = *source;
            out_mod->src_data = src_data;
            out_mod->src_size = src_size;
            out_mod->module_id = meta.module_id;
            out_mod->module_version = meta.module_version;
            out_mod->source_crc32 = source_crc32;
            out_mod->exec_mode = ESPB_AOT_EXEC_JIT_FALLBACK;
            out_mod->stale_replaced = false;
            return ESPB_OK;
        }
    }

#if CONFIG_ESPB_INTERPRETER_ENABLED
    if (o.allow_interp_fallback) {
        clear_jit_bindings_for_interp(inst);
        out_mod->module = mod;
        out_mod->instance = inst;
        out_mod->source = *source;
        out_mod->src_data = src_data;
        out_mod->src_size = src_size;
        out_mod->module_id = meta.module_id;
        out_mod->module_version = meta.module_version;
        out_mod->source_crc32 = source_crc32;
        out_mod->exec_mode = ESPB_AOT_EXEC_INTERP_FALLBACK;
        out_mod->stale_replaced = false;
        return ESPB_OK;
    }
#endif

    espb_free_instance(inst);
    espb_free_module(mod);
    if (source->release) {
        source->release(source->ctx, src_data, src_size);
    }
    memset(out_mod, 0, sizeof(*out_mod));
    return final_err;
}

EspbResult espb_aot_runtime_module_resolve(const EspbAotRuntimeModule *rt_mod,
                                           const char *func_name,
                                           uint32_t *out_global_func_idx) {
    if (!rt_mod || !rt_mod->instance || !rt_mod->module ||
        !func_name || !out_global_func_idx) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    const uint32_t func_imports = rt_mod->module->num_imported_funcs;
    for (uint32_t i = 0; i < rt_mod->module->num_exports; ++i) {
        const EspbExportDesc *exp = &rt_mod->module->exports[i];
        if (exp->kind == ESPB_IMPORT_KIND_FUNC &&
            exp->name && strcmp(exp->name, func_name) == 0) {
            if (exp->index >= rt_mod->module->num_functions) {
                return ESPB_ERR_INVALID_FUNC_INDEX;
            }
            *out_global_func_idx = exp->index + func_imports;
            return ESPB_OK;
        }
    }
    return ESPB_ERR_INVALID_FUNC_INDEX;
}

EspbResult espb_aot_runtime_module_call_index(EspbAotRuntimeModule *rt_mod,
                                              uint32_t global_func_idx,
                                              const Value *args,
                                              uint32_t num_args,
                                              Value *results) {
    (void)num_args;
    if (!rt_mod || !rt_mod->instance || !rt_mod->module) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (global_func_idx < rt_mod->module->num_imported_funcs ||
        global_func_idx >= rt_mod->module->num_imported_funcs +
                           rt_mod->module->num_functions) {
        return ESPB_ERR_INVALID_FUNC_INDEX;
    }

    EspbResult jit_res = ESPB_OK;
    if (espb_try_call_jit_compiled(rt_mod->instance, global_func_idx, args, results, &jit_res)) {
        return jit_res;
    }

#if CONFIG_ESPB_INTERPRETER_ENABLED
    ExecutionContext *exec_ctx = init_execution_context();
    if (!exec_ctx) {
        return ESPB_ERR_MEMORY_ALLOC;
    }
    EspbResult res = espb_execute_function(rt_mod->instance, exec_ctx, global_func_idx, args, results);
    free_execution_context(exec_ctx);
    return res;
#else
    return espb_execute_function_jit_only(rt_mod->instance, NULL, global_func_idx, args, results);
#endif
}

EspbResult espb_aot_runtime_module_call(EspbAotRuntimeModule *rt_mod,
                                        const char *func_name,
                                        const Value *args,
                                        uint32_t num_args,
                                        Value *results) {
    uint32_t global_func_idx = 0u;
    EspbResult res = espb_aot_runtime_module_resolve(rt_mod, func_name, &global_func_idx);
    if (res != ESPB_OK) {
        return res;
    }
    return espb_aot_runtime_module_call_index(rt_mod, global_func_idx,
                                               args, num_args, results);
}

void espb_aot_runtime_module_unload(EspbAotRuntimeModule *rt_mod) {
    if (!rt_mod) {
        return;
    }
    if (rt_mod->aot_handle.is_mapped) {
        espb_aot_unload_module(rt_mod->instance, &rt_mod->aot_handle);
    }
    if (rt_mod->instance) {
        espb_free_instance(rt_mod->instance);
        rt_mod->instance = NULL;
    }
    if (rt_mod->module) {
        espb_free_module(rt_mod->module);
        rt_mod->module = NULL;
    }
    if (rt_mod->source.release && rt_mod->src_data) {
        rt_mod->source.release(rt_mod->source.ctx, rt_mod->src_data, rt_mod->src_size);
    }
    memset(rt_mod, 0, sizeof(*rt_mod));
}

#endif /* CONFIG_ESPB_ENABLE_AOT */

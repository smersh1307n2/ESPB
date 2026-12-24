/*
 * espb component - On-device AOT module compiler (contiguous XIP + GOT ABI v2)
 * Compiled only when CONFIG_ESPB_ENABLE_AOT=y.
 */
#include "espb_aot.h"

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT

#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_aot_compiler";

typedef struct {
    void *jit_code;
    void *jit_code_internal;
    size_t jit_code_size;
    bool is_jit_compiled;
    bool jit_compile_failed;
    uint8_t jit_internal_abi;
    uint8_t jit_internal_i32_abi;
    uint8_t jit_num_args;
    uint8_t jit_max_reg_used;
    uint8_t jit_call_zero_mask;
    uint8_t jit_i32_high_clear_mask;
    bool jit_compact_call_frame;
    uint16_t jit_ssa_frame_regs;
    uint8_t jit_vreg_phys_lo[16];
    uint8_t jit_vreg_phys_hi[16];
} SavedFuncJitMeta;

static inline size_t align_up_sz(size_t v, size_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

EspbResult espb_aot_compile_module_ex(EspbInstance *instance,
                                      uint32_t module_id,
                                      uint32_t module_version,
                                      uint32_t source_crc32) {
    if (!instance || !instance->module || !instance->module->function_bodies) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (!espb_aot_got_is_initialized()) {
        ESP_LOGE(TAG, "GOT must be initialized before espb_aot_compile_module()");
        return ESPB_ERR_INVALID_STATE;
    }

    const EspbModule *mod = instance->module;
    const uint32_t nfuncs = mod->num_functions;
    if (nfuncs == 0u) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    /* Estimate generous contiguous RAM staging buffer (no IRAM consumed!). */
    size_t total_bc = 0u;
    for (uint32_t i = 0; i < nfuncs; ++i) {
        total_bc += mod->function_bodies[i].code_size;
    }
    size_t code_cap = total_bc * 4u + nfuncs * 64u;
    if (code_cap < 4096u) code_cap = 4096u;
    if (code_cap > 65536u) code_cap = 65536u;

    ESP_LOGI(TAG, "AOT staging: funcs=%lu bytecode=%lu cap=%lu free=%lu largest=%lu",
             (unsigned long)nfuncs, (unsigned long)total_bc, (unsigned long)code_cap,
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    uint8_t *code_buf = (uint8_t *)malloc(code_cap);
    SavedFuncJitMeta *saved = (SavedFuncJitMeta *)calloc(nfuncs, sizeof(SavedFuncJitMeta));
    EspbAotFuncDesc *descs = (EspbAotFuncDesc *)calloc(nfuncs, sizeof(EspbAotFuncDesc));
    if (!code_buf || !saved || !descs) {
        free(code_buf);
        free(saved);
        free(descs);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    /* Save existing JIT metadata and clear transiently so AOT compiles fresh
     * into the single contiguous staging buffer for PC-relative intra-module calls. */
    for (uint32_t i = 0; i < nfuncs; ++i) {
        EspbFunctionBody *b = &mod->function_bodies[i];
        saved[i].jit_code = b->jit_code;
        saved[i].jit_code_internal = b->jit_code_internal;
        saved[i].jit_code_size = b->jit_code_size;
        saved[i].is_jit_compiled = b->is_jit_compiled;
        saved[i].jit_compile_failed = b->jit_compile_failed;
        saved[i].jit_internal_abi = b->jit_internal_abi;
        saved[i].jit_internal_i32_abi = b->jit_internal_i32_abi;
        saved[i].jit_num_args = b->jit_num_args;
        saved[i].jit_max_reg_used = b->jit_max_reg_used;
        saved[i].jit_call_zero_mask = b->jit_call_zero_mask;
        saved[i].jit_i32_high_clear_mask = b->jit_i32_high_clear_mask;
        saved[i].jit_compact_call_frame = b->jit_compact_call_frame;
        saved[i].jit_ssa_frame_regs = b->jit_ssa_frame_regs;
        memcpy(saved[i].jit_vreg_phys_lo, b->jit_vreg_phys_lo, sizeof(b->jit_vreg_phys_lo));
        memcpy(saved[i].jit_vreg_phys_hi, b->jit_vreg_phys_hi, sizeof(b->jit_vreg_phys_hi));

        b->jit_code = NULL;
        b->jit_code_internal = NULL;
        b->jit_code_size = 0;
        b->is_jit_compiled = false;
        b->jit_compile_failed = false;
        b->jit_internal_abi = 0;
        b->jit_internal_i32_abi = 0;
        b->jit_compact_call_frame = false;
        b->jit_call_zero_mask = 0xFFu;
    }

    size_t cursor = 0u;
    uint32_t compiled_count = 0u;
    bool staging_exhausted = false;
    uint32_t mod_flags = ESPB_AOT_MOD_FLAG_XIP_READY;

    espb_aot_codegen_set_active(true);

    /* Match precompile order: leaf functions first, then non-leaf in reverse
     * index order so callees expose PC-relative internal entries before callers. */
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t step = 0; step < nfuncs; ++step) {
            const uint32_t i = (pass == 0) ? step : (nfuncs - 1u - step);
            EspbFunctionBody *b = &mod->function_bodies[i];
            const bool is_leaf = (b->header.flags & ESPB_FUNC_FLAG_IS_LEAF) != 0;
            if ((pass == 0 && !is_leaf) || (pass == 1 && is_leaf)) {
                continue;
            }

            cursor = align_up_sz(cursor, 4u);
            if (cursor >= code_cap) {
                ESP_LOGE(TAG, "AOT staging buffer exhausted (%u bytes)", (unsigned)code_cap);
                staging_exhausted = true;
                break;
            }
            size_t fsize = 0u;
            const uint32_t gidx = i + mod->num_imported_funcs;
            EspbResult cr = espb_jit_compile_into_buf(
                instance, gidx, b, code_buf + cursor, code_cap - cursor, &fsize);
            if (cr != ESPB_OK || fsize == 0u) {
                ESP_LOGW(TAG, "AOT skipped func local=%u (res=%d)", (unsigned)i, (int)cr);
                b->jit_code = NULL;
                b->jit_code_internal = NULL;
                b->is_jit_compiled = false;
                continue;
            }

            b->jit_code = code_buf + cursor;
            b->jit_code_size = fsize;
            b->is_jit_compiled = true;

            EspbAotFuncDesc *d = &descs[compiled_count++];
            d->local_func_idx = i;
            d->entry_offset = (uint32_t)cursor;
            if (b->jit_code_internal &&
                (uintptr_t)b->jit_code_internal >= (uintptr_t)(code_buf + cursor) &&
                (uintptr_t)b->jit_code_internal < (uintptr_t)(code_buf + cursor + fsize)) {
                d->internal_entry_offset = (uint32_t)((uintptr_t)b->jit_code_internal - (uintptr_t)code_buf);
                mod_flags |= ESPB_AOT_MOD_FLAG_INTERNAL_ABI;
            } else {
                d->internal_entry_offset = UINT32_MAX;
            }
            d->code_size = (uint32_t)fsize;
            d->jit_internal_abi = b->jit_internal_abi;
            d->jit_internal_i32_abi = b->jit_internal_i32_abi;
            d->jit_num_args = b->jit_num_args;
            d->jit_max_reg_used = b->jit_max_reg_used;
            d->jit_call_zero_mask = b->jit_call_zero_mask;
            d->jit_i32_high_clear_mask = b->jit_i32_high_clear_mask;
            d->jit_compact_call_frame = b->jit_compact_call_frame ? 1u : 0u;
            d->jit_ssa_frame_regs = b->jit_ssa_frame_regs;
            memcpy(d->jit_vreg_phys_lo, b->jit_vreg_phys_lo, sizeof(d->jit_vreg_phys_lo));
            memcpy(d->jit_vreg_phys_hi, b->jit_vreg_phys_hi, sizeof(d->jit_vreg_phys_hi));

            cursor += fsize;
        }
    }

    espb_aot_codegen_set_active(false);

    /* Restore original function metadata (no staging RAM pointers left behind). */
    for (uint32_t i = 0; i < nfuncs; ++i) {
        EspbFunctionBody *b = &mod->function_bodies[i];
        b->jit_code = saved[i].jit_code;
        b->jit_code_internal = saved[i].jit_code_internal;
        b->jit_code_size = saved[i].jit_code_size;
        b->is_jit_compiled = saved[i].is_jit_compiled;
        b->jit_compile_failed = saved[i].jit_compile_failed;
        b->jit_internal_abi = saved[i].jit_internal_abi;
        b->jit_internal_i32_abi = saved[i].jit_internal_i32_abi;
        b->jit_num_args = saved[i].jit_num_args;
        b->jit_max_reg_used = saved[i].jit_max_reg_used;
        b->jit_call_zero_mask = saved[i].jit_call_zero_mask;
        b->jit_i32_high_clear_mask = saved[i].jit_i32_high_clear_mask;
        b->jit_compact_call_frame = saved[i].jit_compact_call_frame;
        b->jit_ssa_frame_regs = saved[i].jit_ssa_frame_regs;
        memcpy(b->jit_vreg_phys_lo, saved[i].jit_vreg_phys_lo, sizeof(b->jit_vreg_phys_lo));
        memcpy(b->jit_vreg_phys_hi, saved[i].jit_vreg_phys_hi, sizeof(b->jit_vreg_phys_hi));
    }
    free(saved);

    if (staging_exhausted) {
        free(code_buf);
        free(descs);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    if (compiled_count == 0u) {
        free(code_buf);
        free(descs);
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }

    const size_t code_size = align_up_sz(cursor, 4u);
    const size_t code_off = align_up_sz(sizeof(EspbAotModuleHeader), 4u);
    const size_t func_off = align_up_sz(code_off + code_size, 4u);
    const size_t obj_size = func_off + compiled_count * sizeof(EspbAotFuncDesc);

    uint8_t *obj = (uint8_t *)calloc(1u, obj_size);
    if (!obj) {
        free(code_buf);
        free(descs);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    EspbAotModuleHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ESPB_AOT_MAGIC_MOD;
    hdr.format_version = ESPB_AOT_FMT_VER;
    hdr.arch_id = ESPB_AOT_ARCH_ID;
    hdr.got_abi_version = ESPB_AOT_GOT_VER;
    hdr.got_base_addr = ESPB_AOT_GOT_BASE;
    hdr.instance_hash = espb_aot_instance_layout_hash();
    hdr.source_crc32 = source_crc32;
    hdr.code_offset = (uint32_t)code_off;
    hdr.code_size = (uint32_t)code_size;
    hdr.func_count = compiled_count;
    hdr.func_table_off = (uint32_t)func_off;
    hdr.reloc_count = 0u;
    hdr.reloc_table_off = 0u;
    hdr.mod_crc32 = 0u;

    memcpy(obj, &hdr, sizeof(hdr));
    memcpy(obj + code_off, code_buf, cursor);
    memcpy(obj + func_off, descs, compiled_count * sizeof(EspbAotFuncDesc));
    hdr.mod_crc32 = espb_aot_calc_module_crc32(obj, obj_size);
    memcpy(obj, &hdr, sizeof(hdr));

    free(code_buf);
    free(descs);

    uint32_t stored_off = 0u;
    EspbResult wr = espb_aot_store_write_module_ex(
        module_id, module_version, source_crc32, mod_flags, obj, obj_size, &stored_off);
    free(obj);
    if (wr == ESPB_OK) {
        ESP_LOGI(TAG, "Compiled & stored AOT module 0x%08lx ver=%lu funcs=%lu/%lu code=%u B obj=%u B off=0x%lx",
                 (unsigned long)module_id, (unsigned long)module_version,
                 (unsigned long)compiled_count, (unsigned long)nfuncs,
                 (unsigned)code_size, (unsigned)obj_size, (unsigned long)stored_off);
    }
    return wr;
}

EspbResult espb_aot_compile_module(EspbInstance *instance,
                                   uint32_t module_id,
                                   uint32_t module_version) {
    return espb_aot_compile_module_ex(instance, module_id, module_version, 0u);
}

#endif /* CONFIG_ESPB_ENABLE_AOT */

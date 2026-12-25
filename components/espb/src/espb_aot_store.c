/*
 * espb component - Power-fail-safe A/B AOT Flash Store & XIP Loader
 * Thin AOT specialization backed by the unified EspbBlobStore engine.
 * Compiled only when CONFIG_ESPB_ENABLE_AOT=y.
 */
#include "espb_aot.h"

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT

#include "espb_jit.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_cpu.h"
#include "rom/cache.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_aot_store";

/* Guarantee binary identity between legacy espb_aot v3 layout and EspbBlobStore. */
_Static_assert(sizeof(EspbAotSuperblock) == sizeof(EspbBlobSuperblock),
               "EspbAotSuperblock size must match EspbBlobSuperblock");
_Static_assert(offsetof(EspbAotSuperblock, sb_crc32) == offsetof(EspbBlobSuperblock, sb_crc32),
               "EspbAotSuperblock.sb_crc32 offset mismatch");
_Static_assert(sizeof(EspbAotCatalogEntry) == sizeof(EspbBlobCatalogEntry),
               "EspbAotCatalogEntry size must match EspbBlobCatalogEntry");
_Static_assert(offsetof(EspbAotCatalogEntry, module_id) == offsetof(EspbBlobCatalogEntry, id),
               "EspbAotCatalogEntry.module_id offset mismatch");
_Static_assert(offsetof(EspbAotCatalogEntry, module_version) == offsetof(EspbBlobCatalogEntry, version),
               "EspbAotCatalogEntry.module_version offset mismatch");
_Static_assert(offsetof(EspbAotCatalogEntry, mod_crc32) == offsetof(EspbBlobCatalogEntry, mod_crc32),
               "EspbAotCatalogEntry.mod_crc32 offset mismatch");
_Static_assert(ESPB_AOT_OFF_POOL == ESPB_BLOB_OFF_POOL, "OFF_POOL mismatch");
_Static_assert(ESPB_AOT_MAX_MODULES == ESPB_BLOB_MAX_ENTRIES, "MAX_MODULES mismatch");

static EspbBlobStore s_aot_store;

uint32_t espb_aot_calc_bytes_crc32(const uint8_t *data, size_t size) {
    return espb_blob_calc_bytes_crc32(data, size);
}

uint32_t espb_aot_calc_module_crc32(const uint8_t *obj, size_t obj_size) {
    if (!obj || obj_size < sizeof(EspbAotModuleHeader)) {
        return 0u;
    }
    const size_t crc_off = offsetof(EspbAotModuleHeader, mod_crc32);
    const size_t crc_end = crc_off + sizeof(uint32_t);
    const uint32_t zero = 0u;
    uint32_t crc = esp_rom_crc32_le(0, obj, crc_off);
    crc = esp_rom_crc32_le(crc, (const uint8_t *)&zero, sizeof(zero));
    if (obj_size > crc_end) {
        crc = esp_rom_crc32_le(crc, obj + crc_end, obj_size - crc_end);
    }
    return crc;
}

static uint32_t crc32_zeros(uint32_t crc, size_t len) {
    static const uint8_t kZeros[32] = {0};
    while (len > 0u) {
        const size_t n = (len > sizeof(kZeros)) ? sizeof(kZeros) : len;
        crc = esp_rom_crc32_le(crc, kZeros, n);
        len -= n;
    }
    return crc;
}

static bool validate_module_header(const EspbAotModuleHeader *hdr, size_t obj_size) {
    if (!hdr || obj_size < sizeof(EspbAotModuleHeader)) {
        return false;
    }
    if (hdr->magic != ESPB_AOT_MAGIC_MOD) {
        ESP_LOGW(TAG, "Invalid module magic: 0x%08lx", (unsigned long)hdr->magic);
        return false;
    }
    if (hdr->format_version != ESPB_AOT_FMT_VER) {
        ESP_LOGW(TAG, "Unsupported module format_version: %u", (unsigned)hdr->format_version);
        return false;
    }
    if (hdr->arch_id != ESPB_AOT_ARCH_ID) {
        ESP_LOGW(TAG, "Mismatched arch_id: %u (expected %u)",
                 (unsigned)hdr->arch_id, (unsigned)ESPB_AOT_ARCH_ID);
        return false;
    }
    if (hdr->got_abi_version != ESPB_AOT_GOT_VER) {
        ESP_LOGW(TAG, "Mismatched got_abi_version: %lu (expected %u)",
                 (unsigned long)hdr->got_abi_version, (unsigned)ESPB_AOT_GOT_VER);
        return false;
    }
    if (hdr->got_base_addr != ESPB_AOT_GOT_BASE) {
        ESP_LOGW(TAG, "Mismatched got_base_addr: 0x%08lx (expected 0x%08lx)",
                 (unsigned long)hdr->got_base_addr, (unsigned long)ESPB_AOT_GOT_BASE);
        return false;
    }
    const uint32_t expected_hash = espb_aot_instance_layout_hash();
    if (hdr->instance_hash != expected_hash) {
        ESP_LOGW(TAG, "Mismatched instance_hash: 0x%08lx (expected 0x%08lx)",
                 (unsigned long)hdr->instance_hash, (unsigned long)expected_hash);
        return false;
    }
    if ((hdr->code_offset & 3u) != 0u ||
        hdr->code_offset < sizeof(EspbAotModuleHeader) ||
        hdr->code_offset > obj_size ||
        hdr->code_size > obj_size - hdr->code_offset) {
        ESP_LOGW(TAG, "Invalid code bounds off=%lu size=%lu obj=%u",
                 (unsigned long)hdr->code_offset, (unsigned long)hdr->code_size, (unsigned)obj_size);
        return false;
    }
    const size_t func_bytes = (size_t)hdr->func_count * sizeof(EspbAotFuncDesc);
    if (hdr->func_count > 0u) {
        if (hdr->func_table_off > obj_size || func_bytes > obj_size - hdr->func_table_off) {
            ESP_LOGW(TAG, "Invalid func table bounds off=%lu count=%lu obj=%u",
                     (unsigned long)hdr->func_table_off, (unsigned long)hdr->func_count, (unsigned)obj_size);
            return false;
        }
    }
    if (hdr->reloc_count > 0u) {
        if (hdr->reloc_table_off > obj_size) {
            return false;
        }
    }
    return true;
}

static void blob_entry_to_aot(const EspbBlobCatalogEntry *src, EspbAotCatalogEntry *dst) {
    dst->module_id = src->id;
    dst->module_version = src->version;
    dst->source_crc32 = src->source_crc32;
    dst->data_offset = src->data_offset;
    dst->total_size = src->total_size;
    dst->abi_version = src->abi_version;
    dst->instance_hash = src->instance_hash;
    dst->flags = src->flags;
    dst->mod_crc32 = src->mod_crc32;
}

EspbResult espb_aot_store_init(const char *partition_label) {
    const char *label = (partition_label && partition_label[0]) ? partition_label : ESPB_AOT_PARTITION_LABEL;
    const EspbBlobStoreConfig cfg = {
        .partition_label = label,
        .partition_subtype = ESPB_AOT_PARTITION_SUBTYPE,
        .magic_sb = ESPB_AOT_MAGIC_SB,
        .format_version = ESPB_AOT_FMT_VER,
        .mmap_type = ESP_PARTITION_MMAP_INST,
    };
    const EspbResult res = espb_blob_store_init(&s_aot_store, &cfg);
    if (res == ESPB_OK) {
        ESP_LOGI(TAG, "AOT store '%s' ready: addr=0x%08lx size=0x%lx gen=%lu cat=%u count=%lu",
                 label,
                 (unsigned long)s_aot_store.part->address,
                 (unsigned long)s_aot_store.part->size,
                 (unsigned long)s_aot_store.sb.generation,
                 (unsigned)s_aot_store.sb.active_catalog,
                 (unsigned long)s_aot_store.sb.catalog_count);
    }
    return res;
}

EspbResult espb_aot_store_get_info(uint32_t *out_generation, uint16_t *out_active_catalog, uint32_t *out_count) {
    return espb_blob_store_get_info(&s_aot_store, out_generation, out_active_catalog, out_count);
}

EspbResult espb_aot_store_get_space_info(EspbBlobSpaceInfo *out_space) {
    return espb_blob_store_get_space_info(&s_aot_store, out_space);
}

EspbResult espb_aot_store_find(uint32_t module_id, EspbAotCatalogEntry *out_entry) {
    EspbBlobCatalogEntry blob_entry;
    const EspbResult res = espb_blob_store_find(&s_aot_store, module_id, &blob_entry);
    if (res == ESPB_OK && out_entry) {
        blob_entry_to_aot(&blob_entry, out_entry);
    }
    return res;
}

EspbResult espb_aot_store_write_module_ex(uint32_t module_id,
                                          uint32_t module_version,
                                          uint32_t source_crc32,
                                          uint32_t flags,
                                          const uint8_t *obj,
                                          size_t obj_size,
                                          uint32_t *out_data_offset) {
    if (!s_aot_store.initialized || !s_aot_store.part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!obj || obj_size < sizeof(EspbAotModuleHeader) || obj_size > s_aot_store.part->size) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    EspbAotModuleHeader hdr;
    memcpy(&hdr, obj, sizeof(hdr));
    if (!validate_module_header(&hdr, obj_size)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    const uint32_t calc_crc = espb_aot_calc_module_crc32(obj, obj_size);
    if (hdr.mod_crc32 != calc_crc) {
        ESP_LOGE(TAG, "Input module CRC mismatch: hdr=0x%08lx calc=0x%08lx",
                 (unsigned long)hdr.mod_crc32, (unsigned long)calc_crc);
        return ESPB_ERR_VALIDATION_FAILED;
    }

    EspbBlobWriter w;
    EspbResult res = espb_blob_store_write_begin(
        &s_aot_store, &w,
        module_id,
        module_version,
        (source_crc32 != 0u) ? source_crc32 : hdr.source_crc32,
        ESPB_AOT_GOT_VER,
        espb_aot_instance_layout_hash(),
        flags,
        obj_size);
    if (res != ESPB_OK) {
        return res;
    }
    espb_blob_store_writer_set_crc_skip(&w, offsetof(EspbAotModuleHeader, mod_crc32), sizeof(uint32_t));
    res = espb_blob_store_write_chunk(&w, obj, obj_size);
    if (res != ESPB_OK) {
        espb_blob_store_write_abort(&w);
        return res;
    }
    return espb_blob_store_write_commit(&w, hdr.mod_crc32, out_data_offset);
}

EspbResult espb_aot_store_write_module_parts(uint32_t module_id,
                                             uint32_t module_version,
                                             uint32_t source_crc32,
                                             uint32_t flags,
                                             const EspbAotModuleHeader *hdr,
                                             const uint8_t *code_buf,
                                             size_t code_bytes,
                                             const EspbAotFuncDesc *descs,
                                             uint32_t *out_data_offset) {
    if (!s_aot_store.initialized || !s_aot_store.part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!hdr || (code_bytes > 0u && !code_buf) || (hdr->func_count > 0u && !descs)) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    const size_t func_bytes = (size_t)hdr->func_count * sizeof(EspbAotFuncDesc);
    if (hdr->func_count > 0u && func_bytes / sizeof(EspbAotFuncDesc) != hdr->func_count) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (hdr->func_table_off > SIZE_MAX - func_bytes) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    const size_t obj_size = (size_t)hdr->func_table_off + func_bytes;
    if (obj_size < sizeof(EspbAotModuleHeader) || obj_size > s_aot_store.part->size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (!validate_module_header(hdr, obj_size)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    if (code_bytes > hdr->code_size ||
        hdr->code_offset > hdr->func_table_off ||
        hdr->code_size > hdr->func_table_off - hdr->code_offset) {
        return ESPB_ERR_VALIDATION_FAILED;
    }

    /* Compute final mod_crc32 in memory first so the single streaming write stores
     * the final header with zero extra Flash writes or erase cycles. */
    EspbAotModuleHeader local_hdr = *hdr;
    EspbAotModuleHeader crc_hdr = *hdr;
    crc_hdr.mod_crc32 = 0u;
    uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)&crc_hdr, sizeof(crc_hdr));
    crc = crc32_zeros(crc, (size_t)local_hdr.code_offset - sizeof(crc_hdr));
    if (code_bytes > 0u) {
        crc = esp_rom_crc32_le(crc, code_buf, code_bytes);
    }
    crc = crc32_zeros(crc, (size_t)local_hdr.func_table_off - ((size_t)local_hdr.code_offset + code_bytes));
    if (func_bytes > 0u) {
        crc = esp_rom_crc32_le(crc, (const uint8_t *)descs, func_bytes);
    }
    local_hdr.mod_crc32 = crc;

    EspbBlobWriter w;
    EspbResult res = espb_blob_store_write_begin(
        &s_aot_store, &w,
        module_id,
        module_version,
        (source_crc32 != 0u) ? source_crc32 : local_hdr.source_crc32,
        ESPB_AOT_GOT_VER,
        espb_aot_instance_layout_hash(),
        flags,
        obj_size);
    if (res != ESPB_OK) {
        return res;
    }
    espb_blob_store_writer_set_crc_skip(&w, offsetof(EspbAotModuleHeader, mod_crc32), sizeof(uint32_t));

    res = espb_blob_store_write_chunk(&w, &local_hdr, sizeof(local_hdr));
    if (res == ESPB_OK) {
        res = espb_blob_store_write_zeros(&w, (size_t)local_hdr.code_offset - sizeof(local_hdr));
    }
    if (res == ESPB_OK && code_bytes > 0u) {
        res = espb_blob_store_write_chunk(&w, code_buf, code_bytes);
    }
    if (res == ESPB_OK) {
        res = espb_blob_store_write_zeros(
            &w, (size_t)local_hdr.func_table_off - ((size_t)local_hdr.code_offset + code_bytes));
    }
    if (res == ESPB_OK && func_bytes > 0u) {
        res = espb_blob_store_write_chunk(&w, descs, func_bytes);
    }
    if (res != ESPB_OK) {
        espb_blob_store_write_abort(&w);
        return res;
    }
    return espb_blob_store_write_commit(&w, local_hdr.mod_crc32, out_data_offset);
}

EspbResult espb_aot_store_write_module(uint32_t module_id,
                                       uint32_t module_version,
                                       uint32_t flags,
                                       const uint8_t *obj,
                                       size_t obj_size,
                                       uint32_t *out_data_offset) {
    return espb_aot_store_write_module_ex(
        module_id, module_version, 0u, flags, obj, obj_size, out_data_offset);
}

EspbResult espb_aot_store_remove_module(uint32_t module_id) {
    return espb_blob_store_remove(&s_aot_store, module_id);
}

EspbResult espb_aot_load_module_xip_ex(EspbInstance *instance,
                                       uint32_t module_id,
                                       uint32_t expected_version,
                                       uint32_t expected_source_crc32,
                                       EspbAotModuleHandle *out_handle) {
    if (!s_aot_store.initialized || !s_aot_store.part || !espb_aot_got_is_initialized()) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!instance || !instance->module || !out_handle) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_handle, 0, sizeof(*out_handle));
    out_handle->page_map_slot = -1;

    EspbBlobCatalogEntry blob_entry;
    EspbResult res = espb_blob_store_find(&s_aot_store, module_id, &blob_entry);
    if (res != ESPB_OK) {
        return res;
    }
    if (expected_version != 0u && blob_entry.version != expected_version) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if (expected_source_crc32 != 0u && blob_entry.source_crc32 != expected_source_crc32) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if (blob_entry.abi_version != ESPB_AOT_GOT_VER ||
        blob_entry.instance_hash != espb_aot_instance_layout_hash()) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if ((blob_entry.data_offset % ESPB_BLOB_OBJECT_ALIGN) != 0u ||
        blob_entry.data_offset < ESPB_AOT_OFF_POOL ||
        blob_entry.data_offset >= s_aot_store.part->size ||
        blob_entry.total_size < sizeof(EspbAotModuleHeader) ||
        (size_t)blob_entry.total_size > (size_t)(s_aot_store.part->size - blob_entry.data_offset)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }

    /* Validate header, CRC32, and func descriptors via byte-safe Flash reads
     * (avoids unaligned loads from IROM INST mappings on Xtensa). */
    EspbAotModuleHeader hdr;
    if (espb_blob_store_read(&s_aot_store, blob_entry.data_offset, &hdr, sizeof(hdr)) != ESPB_OK) {
        return ESPB_ERR_RUNTIME_ERROR;
    }
    if (!validate_module_header(&hdr, blob_entry.total_size)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    if (expected_source_crc32 != 0u && hdr.source_crc32 != 0u &&
        hdr.source_crc32 != expected_source_crc32) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    uint32_t flash_crc = 0u;
    if (!espb_blob_store_calc_flash_crc32(&s_aot_store,
                                          blob_entry.data_offset,
                                          blob_entry.total_size,
                                          offsetof(EspbAotModuleHeader, mod_crc32),
                                          sizeof(uint32_t),
                                          &flash_crc) ||
        flash_crc != blob_entry.mod_crc32 || flash_crc != hdr.mod_crc32) {
        ESP_LOGE(TAG, "AOT module 0x%08lx CRC mismatch on load", (unsigned long)module_id);
        return ESPB_ERR_VALIDATION_FAILED;
    }

    EspbAotFuncDesc *descs = NULL;
    if (hdr.func_count > 0u) {
        descs = (EspbAotFuncDesc *)malloc(hdr.func_count * sizeof(EspbAotFuncDesc));
        if (!descs) {
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        if (espb_blob_store_read(&s_aot_store,
                                 blob_entry.data_offset + hdr.func_table_off,
                                 descs,
                                 hdr.func_count * sizeof(EspbAotFuncDesc)) != ESPB_OK) {
            free(descs);
            return ESPB_ERR_RUNTIME_ERROR;
        }
        for (uint32_t i = 0; i < hdr.func_count; ++i) {
            const EspbAotFuncDesc *d = &descs[i];
            if (d->local_func_idx >= instance->module->num_functions ||
                d->entry_offset > hdr.code_size ||
                d->code_size > hdr.code_size - d->entry_offset ||
                (d->internal_entry_offset != UINT32_MAX && d->internal_entry_offset >= hdr.code_size)) {
                free(descs);
                return ESPB_ERR_VALIDATION_FAILED;
            }
        }
    }

    EspbBlobMapHandle bmap;
    res = espb_blob_store_map_entry(&s_aot_store, &blob_entry, &bmap);
    if (res != ESPB_OK || !bmap.is_mapped || !bmap.mapped_base) {
        free(descs);
        return (res != ESPB_OK) ? res : ESPB_ERR_MEMORY_ALLOC;
    }

    /* Flush instruction cache on the calling core only (cross-core Cache_Flush(1)
     * without stalling core 1 is unsafe on dual-core ESP32; esp_partition_mmap and
     * spi_flash erase/write already synchronize both cores, and writes refuse active pages). */
#if defined(CONFIG_IDF_TARGET_ESP32)
    Cache_Flush(esp_cpu_get_core_id());
    __asm__ volatile("memw" ::: "memory");
#else
    Cache_Invalidate_ICache_All();
    __asm__ volatile("fence.i" ::: "memory");
#endif

    const uint8_t *xip = bmap.mapped_base;
    const uint8_t *code_base = xip + hdr.code_offset;
    for (uint32_t i = 0; i < hdr.func_count; ++i) {
        const EspbAotFuncDesc *d = &descs[i];
        EspbFunctionBody *body = &instance->module->function_bodies[d->local_func_idx];
        body->jit_code = (void *)(code_base + d->entry_offset);
        body->jit_code_size = d->code_size;
        body->jit_code_internal = (d->internal_entry_offset != UINT32_MAX)
            ? (void *)(code_base + d->internal_entry_offset)
            : NULL;
        body->jit_internal_abi = d->jit_internal_abi;
        body->jit_internal_i32_abi = d->jit_internal_i32_abi;
        body->jit_num_args = d->jit_num_args;
        body->jit_max_reg_used = d->jit_max_reg_used;
        body->jit_call_zero_mask = d->jit_call_zero_mask;
        body->jit_compact_call_frame = (d->jit_compact_call_frame != 0u);
        body->jit_i32_high_clear_mask = d->jit_i32_high_clear_mask;
        body->jit_ssa_frame_regs = d->jit_ssa_frame_regs;
        memcpy(body->jit_vreg_phys_lo, d->jit_vreg_phys_lo, sizeof(body->jit_vreg_phys_lo));
        memcpy(body->jit_vreg_phys_hi, d->jit_vreg_phys_hi, sizeof(body->jit_vreg_phys_hi));
        body->is_jit_compiled = true;

        if (instance->jit_cache) {
            const uint32_t global_func_idx = d->local_func_idx + instance->module->num_imported_funcs;
            espb_jit_cache_insert_owned(instance->jit_cache,
                                        global_func_idx,
                                        body->jit_code,
                                        body->jit_code_size,
                                        ESPB_EXEC_OWNER_AOT_XIP);
        }
    }

    uint32_t compiled_now = 0u;
    for (uint32_t i = 0; i < instance->module->num_functions; ++i) {
        if (instance->module->function_bodies[i].is_jit_compiled) {
            ++compiled_now;
        }
    }
    if (instance->jit_hot_function_count < compiled_now) {
        instance->jit_hot_function_count = compiled_now;
    }

    free(descs);
    out_handle->mmap_handle = bmap.mmap_handle;
    out_handle->page_map_slot = bmap.page_map_slot;
    out_handle->mapped_base = bmap.mapped_base;
    out_handle->mapped_size = bmap.mapped_size;
    out_handle->module_id = bmap.id;
    out_handle->module_version = bmap.version;
    out_handle->source_crc32 = bmap.source_crc32;
    out_handle->func_count = hdr.func_count;
    out_handle->is_mapped = true;
    return ESPB_OK;
}

EspbResult espb_aot_load_module_xip(EspbInstance *instance,
                                    uint32_t module_id,
                                    uint32_t expected_version,
                                    EspbAotModuleHandle *out_handle) {
    return espb_aot_load_module_xip_ex(instance, module_id, expected_version, 0u, out_handle);
}

void espb_aot_unload_module(EspbInstance *instance, EspbAotModuleHandle *handle) {
    if (!handle || !handle->is_mapped) {
        return;
    }
    const uintptr_t base = (uintptr_t)handle->mapped_base;
    const uintptr_t end = base + handle->mapped_size;

    if (instance && instance->module && instance->module->function_bodies) {
        for (uint32_t i = 0; i < instance->module->num_functions; ++i) {
            EspbFunctionBody *body = &instance->module->function_bodies[i];
            const uintptr_t p = (uintptr_t)body->jit_code;
            if (p >= base && p < end) {
                if (instance->jit_cache) {
                    espb_jit_cache_remove(instance->jit_cache, i + instance->module->num_imported_funcs);
                }
                body->jit_code = NULL;
                body->jit_code_internal = NULL;
                body->jit_code_size = 0;
                body->is_jit_compiled = false;
            }
        }
        uint32_t remaining = 0u;
        for (uint32_t i = 0; i < instance->module->num_functions; ++i) {
            if (instance->module->function_bodies[i].is_jit_compiled) {
                ++remaining;
            }
        }
        instance->jit_hot_function_count = remaining;
    }

    EspbBlobMapHandle bmap;
    memset(&bmap, 0, sizeof(bmap));
    bmap.mmap_handle = handle->mmap_handle;
    bmap.mapped_base = handle->mapped_base;
    bmap.mapped_size = handle->mapped_size;
    bmap.page_map_slot = handle->page_map_slot;
    bmap.is_mapped = true;
    espb_blob_store_unmap(&s_aot_store, &bmap);

    memset(handle, 0, sizeof(*handle));
    handle->page_map_slot = -1;
}

static bool s_preload_pending = false;
static uint32_t s_preload_module_id = 0u;
static uint32_t s_preload_expected_version = 0u;
static uint32_t s_preload_expected_source_crc = 0u;
static EspbAotModuleHandle *s_preload_out_handle = NULL;

void espb_aot_set_preload_module_ex(uint32_t module_id,
                                    uint32_t expected_version,
                                    uint32_t expected_source_crc32,
                                    EspbAotModuleHandle *out_handle) {
    s_preload_module_id = module_id;
    s_preload_expected_version = expected_version;
    s_preload_expected_source_crc = expected_source_crc32;
    s_preload_out_handle = out_handle;
    s_preload_pending = (out_handle != NULL);
}

void espb_aot_set_preload_module(uint32_t module_id,
                                 uint32_t expected_version,
                                 EspbAotModuleHandle *out_handle) {
    espb_aot_set_preload_module_ex(module_id, expected_version, 0u, out_handle);
}

bool espb_aot_try_preload_pending(EspbInstance *instance) {
    if (!s_preload_pending || !instance) {
        return false;
    }
    const uint32_t mod_id = s_preload_module_id;
    const uint32_t exp_ver = s_preload_expected_version;
    const uint32_t exp_crc = s_preload_expected_source_crc;
    EspbAotModuleHandle *out_h = s_preload_out_handle;
    s_preload_pending = false;
    s_preload_expected_source_crc = 0u;
    s_preload_out_handle = NULL;
    EspbResult res = espb_aot_load_module_xip_ex(instance, mod_id, exp_ver, exp_crc, out_h);
    if (res == ESPB_OK) {
        ESP_LOGI(TAG, "Preloaded AOT module 0x%08lx (ver=%lu, funcs=%lu) via Flash XIP",
                 (unsigned long)mod_id, (unsigned long)out_h->module_version, (unsigned long)out_h->func_count);
        return true;
    }
    ESP_LOGW(TAG, "AOT preload missed/failed for 0x%08lx (res=%d)", (unsigned long)mod_id, (int)res);
    return false;
}

#endif /* CONFIG_ESPB_ENABLE_AOT */

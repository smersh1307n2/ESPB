/*
 * espb component - Power-fail-safe A/B packed Flash blob store.
 * Compiled only when CONFIG_ESPB_ENABLE_BLOB_STORE=y or CONFIG_ESPB_ENABLE_AOT=y.
 */
#include "espb_blob_store.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "esp_log.h"
#include "esp_rom_crc.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_blob_store";

static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static uint32_t sb_offset_for_slot(uint32_t slot) {
    return (slot == 0u) ? ESPB_BLOB_OFF_SB_A : ESPB_BLOB_OFF_SB_B;
}

static uint32_t cat_offset_for_slot(uint32_t slot) {
    return (slot == 0u) ? ESPB_BLOB_OFF_CAT_A : ESPB_BLOB_OFF_CAT_B;
}

static uint32_t calc_sb_crc(const EspbBlobSuperblock *sb) {
    return esp_rom_crc32_le(0, (const uint8_t *)sb, offsetof(EspbBlobSuperblock, sb_crc32));
}

static uint32_t calc_cat_crc(const EspbBlobCatalogEntry *cat, uint32_t count) {
    if (count == 0u) {
        return 0u;
    }
    return esp_rom_crc32_le(0, (const uint8_t *)cat, count * sizeof(EspbBlobCatalogEntry));
}

uint32_t espb_blob_calc_bytes_crc32(const uint8_t *data, size_t size) {
    if (!data || size == 0u) {
        return 0u;
    }
    return esp_rom_crc32_le(0, data, size);
}

static uint32_t crc32_update_with_skip(uint32_t crc,
                                       size_t pos,
                                       const uint8_t *data,
                                       size_t len,
                                       size_t skip_off,
                                       size_t skip_len) {
    if (len == 0u) {
        return crc;
    }
    static const uint8_t kZeros[32] = {0};
    const size_t skip_end = skip_off + skip_len;
    if (skip_len == 0u || pos >= skip_end || pos + len <= skip_off) {
        return esp_rom_crc32_le(crc, data, len);
    }
    size_t idx = 0u;
    if (pos < skip_off) {
        const size_t prefix = skip_off - pos;
        crc = esp_rom_crc32_le(crc, data, prefix);
        idx = prefix;
    }
    const size_t zero_end = (skip_end < pos + len) ? (skip_end - pos) : len;
    while (idx < zero_end) {
        const size_t n = ((zero_end - idx) > sizeof(kZeros)) ? sizeof(kZeros) : (zero_end - idx);
        crc = esp_rom_crc32_le(crc, kZeros, n);
        idx += n;
    }
    if (idx < len) {
        crc = esp_rom_crc32_le(crc, data + idx, len - idx);
    }
    return crc;
}

bool espb_blob_store_calc_flash_crc32(const EspbBlobStore *store,
                                      uint32_t flash_off,
                                      size_t obj_size,
                                      size_t crc_skip_off,
                                      size_t crc_skip_len,
                                      uint32_t *out_crc) {
    if (!store || !store->part || obj_size == 0u || !out_crc) {
        return false;
    }
    uint8_t buf[256];
    uint32_t crc = 0u;
    size_t pos = 0u;
    const size_t skip_end = crc_skip_off + crc_skip_len;
    while (pos < obj_size) {
        size_t chunk = obj_size - pos;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        if (esp_partition_read(store->part, flash_off + (uint32_t)pos, buf, chunk) != ESP_OK) {
            return false;
        }
        if (crc_skip_len > 0u && pos < skip_end && pos + chunk > crc_skip_off) {
            const size_t z0 = (crc_skip_off > pos) ? (crc_skip_off - pos) : 0u;
            const size_t z1 = (skip_end < pos + chunk) ? (skip_end - pos) : chunk;
            memset(buf + z0, 0, z1 - z0);
        }
        crc = esp_rom_crc32_le(crc, buf, chunk);
        pos += chunk;
    }
    *out_crc = crc;
    return true;
}

static bool ranges_overlap_u32(uint32_t a0, uint32_t alen, uint32_t b0, uint32_t blen) {
    if (alen == 0u || blen == 0u) {
        return false;
    }
    return (a0 < b0) ? ((b0 - a0) < alen) : ((a0 - b0) < blen);
}

static bool find_overlapping_active_map_end(const EspbBlobStore *store,
                                            uint32_t off,
                                            uint32_t len,
                                            uint64_t *out_skip_to) {
    if (out_skip_to) {
        *out_skip_to = 0u;
    }
    if (!store || len == 0u) {
        return false;
    }
    const uint32_t page_start = off & ~(ESPB_BLOB_MMU_PAGE_SIZE - 1u);
    const uint32_t page_end_off = off + (len - 1u);
    if (page_end_off < off) {
        if (out_skip_to) {
            *out_skip_to = (uint64_t)UINT32_MAX + 1u;
        }
        return true;
    }
    const uint32_t last_page = page_end_off & ~(ESPB_BLOB_MMU_PAGE_SIZE - 1u);
    const uint64_t span_len = (uint64_t)(last_page - page_start) + ESPB_BLOB_MMU_PAGE_SIZE;
    bool hit = false;
    uint64_t max_end = 0u;
    for (uint32_t i = 0; i < ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS; ++i) {
        const EspbBlobActivePageMap *m = &store->page_maps[i];
        if (m->map_size == 0u) {
            continue;
        }
        const uint64_t m_start = (uint64_t)m->map_offset;
        const uint64_t m_end = m_start + (uint64_t)m->map_size;
        const bool overlaps = ((uint64_t)page_start < m_end) &&
                              (m_start < (uint64_t)page_start + span_len);
        if (overlaps) {
            hit = true;
            if (m_end > max_end) {
                max_end = m_end;
            }
        }
    }
    if (hit && out_skip_to) {
        *out_skip_to = max_end;
    }
    return hit;
}

bool espb_blob_store_page_has_active_mapping(const EspbBlobStore *store,
                                             uint32_t off,
                                             uint32_t len) {
    return find_overlapping_active_map_end(store, off, len, NULL);
}

static int acquire_shared_page_map(EspbBlobStore *store,
                                   uint32_t map_offset,
                                   size_t map_size,
                                   const uint8_t **out_base) {
    if (!store || !store->part || !out_base || map_size == 0u ||
        (map_offset % ESPB_BLOB_MMU_PAGE_SIZE) != 0u ||
        (map_size % ESPB_BLOB_MMU_PAGE_SIZE) != 0u) {
        return -1;
    }
    int best = -1;
    for (uint32_t i = 0; i < ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS; ++i) {
        const EspbBlobActivePageMap *m = &store->page_maps[i];
        if (m->map_size == 0u) {
            continue;
        }
        if (m->map_offset <= map_offset &&
            map_size <= m->map_size &&
            (size_t)(map_offset - m->map_offset) <= (m->map_size - map_size)) {
            if (best < 0 || m->map_size < store->page_maps[best].map_size) {
                best = (int)i;
            }
        }
    }
    if (best >= 0) {
        EspbBlobActivePageMap *m = &store->page_maps[best];
        ++m->ref_count;
        *out_base = m->map_base + (map_offset - m->map_offset);
        return best;
    }
    int free_slot = -1;
    for (uint32_t i = 0; i < ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS; ++i) {
        if (store->page_maps[i].map_size == 0u) {
            free_slot = (int)i;
            break;
        }
    }
    if (free_slot < 0) {
        ESP_LOGE(TAG, "Store '%s': no free shared MMU page-map slots (max=%u)",
                 store->cfg.partition_label ? store->cfg.partition_label : "?",
                 (unsigned)ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS);
        return -1;
    }
    const void *map_ptr = NULL;
    esp_partition_mmap_handle_t handle = 0;
    const esp_err_t err = esp_partition_mmap(store->part, map_offset, map_size,
                                             store->cfg.mmap_type, &map_ptr, &handle);
    if (err != ESP_OK || !map_ptr) {
        ESP_LOGE(TAG, "Store '%s': esp_partition_mmap(type=%d) failed: %d",
                 store->cfg.partition_label ? store->cfg.partition_label : "?",
                 (int)store->cfg.mmap_type, (int)err);
        return -1;
    }
    EspbBlobActivePageMap *m = &store->page_maps[free_slot];
    m->map_offset = map_offset;
    m->map_size = map_size;
    m->map_base = (const uint8_t *)map_ptr;
    m->handle = handle;
    m->ref_count = 1u;
    *out_base = m->map_base;
    return free_slot;
}

static void release_shared_page_map(EspbBlobStore *store, int32_t slot) {
    if (!store || slot < 0 || slot >= (int32_t)ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS) {
        return;
    }
    EspbBlobActivePageMap *m = &store->page_maps[slot];
    if (m->map_size == 0u || m->ref_count == 0u) {
        return;
    }
    --m->ref_count;
    if (m->ref_count == 0u) {
        esp_partition_munmap(m->handle);
        memset(m, 0, sizeof(*m));
    }
}

static bool flash_range_is_erased(const EspbBlobStore *store,
                                  uint32_t off,
                                  uint32_t len,
                                  uint64_t *out_dirty_end) {
    uint8_t buf[128];
    uint32_t remaining = len;
    while (remaining != 0u) {
        const uint32_t chunk = (remaining > sizeof(buf)) ? (uint32_t)sizeof(buf) : remaining;
        const uint32_t read_off = off + (remaining - chunk);
        if (esp_partition_read(store->part, read_off, buf, chunk) != ESP_OK) {
            if (out_dirty_end) {
                *out_dirty_end = (uint64_t)read_off + chunk;
            }
            return false;
        }
        /* Scan backwards so the first stale byte found is the last one in [off, off + len). */
        for (uint32_t i = chunk; i > 0u; --i) {
            if (buf[i - 1u] != 0xFFu) {
                if (out_dirty_end) {
                    *out_dirty_end = (uint64_t)read_off + i;
                }
                return false;
            }
        }
        remaining -= chunk;
    }
    return true;
}

static bool range_overlaps_catalog(const EspbBlobStore *store, uint32_t off, uint32_t len) {
    for (uint32_t i = 0; i < store->sb.catalog_count; ++i) {
        if (ranges_overlap_u32(off, len, store->catalog[i].data_offset, store->catalog[i].total_size)) {
            return true;
        }
    }
    for (uint32_t i = 0; i < store->backup_catalog_count; ++i) {
        if (ranges_overlap_u32(off, len, store->backup_catalog[i].data_offset, store->backup_catalog[i].total_size)) {
            return true;
        }
    }
    return false;
}

static bool allocate_pool_slot(const EspbBlobStore *store,
                               uint32_t obj_size,
                               uint32_t chunk_size,
                               uint32_t *out_offset,
                               bool *out_needs_erase,
                               bool *out_blocked_by_active_map) {
    if (out_blocked_by_active_map) {
        *out_blocked_by_active_map = false;
    }
    if (!store || !store->part || !out_offset || !out_needs_erase || obj_size == 0u ||
        chunk_size == 0u || (chunk_size % ESPB_BLOB_SECTOR_SIZE) != 0u ||
        store->part->size <= ESPB_BLOB_OFF_POOL ||
        obj_size > store->part->size - ESPB_BLOB_OFF_POOL) {
        return false;
    }
    bool saw_mapped_free = false;
    const uint32_t last_obj_off = store->part->size - obj_size;
    for (uint32_t off = align_up_u32(ESPB_BLOB_OFF_POOL, ESPB_BLOB_OBJECT_ALIGN);
         off <= last_obj_off; off += ESPB_BLOB_OBJECT_ALIGN) {
        bool overlap = false;
        uint32_t skip_to = off + ESPB_BLOB_OBJECT_ALIGN;
        for (uint32_t i = 0; i < store->sb.catalog_count; ++i) {
            const EspbBlobCatalogEntry *e = &store->catalog[i];
            if (ranges_overlap_u32(off, obj_size, e->data_offset, e->total_size)) {
                overlap = true;
                const uint32_t e_end = e->data_offset + e->total_size;
                if (e_end > skip_to) {
                    skip_to = align_up_u32(e_end, ESPB_BLOB_OBJECT_ALIGN);
                }
            }
        }
        if (overlap) {
            off = skip_to - ESPB_BLOB_OBJECT_ALIGN;
            continue;
        }
        uint64_t map_skip_to = 0u;
        if (find_overlapping_active_map_end(store, off, obj_size, &map_skip_to)) {
            saw_mapped_free = true;
            const uint64_t aligned_skip = (map_skip_to + (ESPB_BLOB_OBJECT_ALIGN - 1u)) &
                                          ~(uint64_t)(ESPB_BLOB_OBJECT_ALIGN - 1u);
            if (aligned_skip <= (uint64_t)off || aligned_skip > (uint64_t)last_obj_off) {
                break;
            }
            off = (uint32_t)aligned_skip - ESPB_BLOB_OBJECT_ALIGN;
            continue;
        }
        uint64_t dirty_end = 0u;
        if (flash_range_is_erased(store, off, obj_size, &dirty_end)) {
            *out_offset = off;
            *out_needs_erase = false;
            return true;
        }

        /*
         * Skip past the last stale byte in [off, off + obj_size). Candidates
         * starting before its aligned end would still overlap that byte, while
         * erased windows starting strictly after it remain eligible without
         * forcing a sector erase.
         */
        const uint64_t aligned_skip = (dirty_end + (ESPB_BLOB_OBJECT_ALIGN - 1u)) &
                                      ~(uint64_t)(ESPB_BLOB_OBJECT_ALIGN - 1u);
        if (aligned_skip <= (uint64_t)off || aligned_skip > (uint64_t)last_obj_off) {
            break;
        }
        off = (uint32_t)aligned_skip - ESPB_BLOB_OBJECT_ALIGN;
    }

    if (chunk_size <= store->part->size - ESPB_BLOB_OFF_POOL) {
        const uint32_t last_sector_off = store->part->size - chunk_size;
        for (uint32_t off = ESPB_BLOB_OFF_POOL; off <= last_sector_off;
             off += ESPB_BLOB_SECTOR_SIZE) {
            if (range_overlaps_catalog(store, off, chunk_size)) {
                continue;
            }
            uint64_t map_skip_to = 0u;
            if (find_overlapping_active_map_end(store, off, chunk_size, &map_skip_to)) {
                saw_mapped_free = true;
                const uint64_t aligned_skip = (map_skip_to + (ESPB_BLOB_SECTOR_SIZE - 1u)) &
                                              ~(uint64_t)(ESPB_BLOB_SECTOR_SIZE - 1u);
                if (aligned_skip <= (uint64_t)off || aligned_skip > (uint64_t)last_sector_off) {
                    break;
                }
                off = (uint32_t)aligned_skip - ESPB_BLOB_SECTOR_SIZE;
                continue;
            }
            *out_offset = off;
            *out_needs_erase = true;
            return true;
        }
    }
    if (out_blocked_by_active_map) {
        *out_blocked_by_active_map = saw_mapped_free;
    }
    return false;
}

static bool load_sb_and_cat(const EspbBlobStore *store,
                            uint32_t slot,
                            EspbBlobSuperblock *out_sb,
                            EspbBlobCatalogEntry *out_cat) {
    EspbBlobSuperblock sb;
    if (esp_partition_read(store->part, sb_offset_for_slot(slot), &sb, sizeof(sb)) != ESP_OK) {
        return false;
    }
    if (sb.magic != store->cfg.magic_sb ||
        sb.format_version != store->cfg.format_version ||
        sb.active_catalog > 1u ||
        sb.catalog_count > ESPB_BLOB_MAX_ENTRIES ||
        sb.generation == 0u) {
        return false;
    }
    if (sb.sb_crc32 != calc_sb_crc(&sb)) {
        ESP_LOGW(TAG, "Store '%s': superblock slot %u CRC mismatch",
                 store->cfg.partition_label, (unsigned)slot);
        return false;
    }
    memset(out_cat, 0, sizeof(EspbBlobCatalogEntry) * ESPB_BLOB_MAX_ENTRIES);
    if (sb.catalog_count > 0u) {
        if (esp_partition_read(store->part,
                               cat_offset_for_slot(sb.active_catalog),
                               out_cat,
                               sb.catalog_count * sizeof(EspbBlobCatalogEntry)) != ESP_OK) {
            return false;
        }
    }
    if (sb.catalog_crc32 != calc_cat_crc(out_cat, sb.catalog_count)) {
        ESP_LOGW(TAG, "Store '%s': catalog slot %u CRC mismatch for SB %u",
                 store->cfg.partition_label, (unsigned)sb.active_catalog, (unsigned)slot);
        return false;
    }
    *out_sb = sb;
    return true;
}

static EspbResult commit_catalog(EspbBlobStore *store,
                                 const EspbBlobCatalogEntry *new_cat,
                                 uint32_t new_count) {
    if (new_count > ESPB_BLOB_MAX_ENTRIES) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    const uint32_t next_cat_slot = (store->sb.generation == 0u) ? 0u : (store->sb.active_catalog ^ 1u);
    const uint32_t next_sb_slot  = (store->sb.generation == 0u) ? 0u : (store->sb_slot ^ 1u);
    const uint32_t next_gen      = store->sb.generation + 1u;

    const uint32_t cat_off = cat_offset_for_slot(next_cat_slot);
    esp_err_t err = esp_partition_erase_range(store->part, cat_off, ESPB_BLOB_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Store '%s': erase catalog slot %u failed: %d",
                 store->cfg.partition_label, (unsigned)next_cat_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    if (new_count > 0u) {
        err = esp_partition_write(store->part, cat_off, new_cat, new_count * sizeof(EspbBlobCatalogEntry));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Store '%s': write catalog slot %u failed: %d",
                     store->cfg.partition_label, (unsigned)next_cat_slot, (int)err);
            return ESPB_ERR_RUNTIME_ERROR;
        }
    }

    EspbBlobSuperblock next_sb;
    memset(&next_sb, 0, sizeof(next_sb));
    next_sb.magic = store->cfg.magic_sb;
    next_sb.format_version = store->cfg.format_version;
    next_sb.active_catalog = (uint16_t)next_cat_slot;
    next_sb.generation = next_gen;
    next_sb.catalog_count = new_count;
    next_sb.catalog_crc32 = calc_cat_crc(new_cat, new_count);
    next_sb.sb_crc32 = calc_sb_crc(&next_sb);

    const uint32_t sb_off = sb_offset_for_slot(next_sb_slot);
    err = esp_partition_erase_range(store->part, sb_off, ESPB_BLOB_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Store '%s': erase superblock slot %u failed: %d",
                 store->cfg.partition_label, (unsigned)next_sb_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    err = esp_partition_write(store->part, sb_off, &next_sb, sizeof(next_sb));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Store '%s': write superblock slot %u failed: %d",
                 store->cfg.partition_label, (unsigned)next_sb_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    EspbBlobSuperblock verify_sb;
    EspbBlobCatalogEntry *verify_cat = (EspbBlobCatalogEntry *)malloc(sizeof(store->catalog));
    if (!verify_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    const bool ok = load_sb_and_cat(store, next_sb_slot, &verify_sb, verify_cat) &&
                    verify_sb.generation == next_gen &&
                    verify_sb.catalog_count == new_count;
    if (!ok) {
        free(verify_cat);
        ESP_LOGE(TAG, "Store '%s': commit verification failed for gen=%lu",
                 store->cfg.partition_label, (unsigned long)next_gen);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    memcpy(store->backup_catalog, store->catalog, sizeof(store->backup_catalog));
    store->backup_catalog_count = store->sb.catalog_count;
    store->sb = verify_sb;
    store->sb_slot = next_sb_slot;
    memcpy(store->catalog, verify_cat, sizeof(store->catalog));
    free(verify_cat);
    return ESPB_OK;
}

EspbResult espb_blob_store_init(EspbBlobStore *store, const EspbBlobStoreConfig *cfg) {
    if (!store || !cfg || !cfg->partition_label || !cfg->partition_label[0]) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    /* Release any stale page maps if caller re-initializes an existing handle. */
    if (store->initialized) {
        espb_blob_store_deinit(store);
    }
    memset(store, 0, sizeof(*store));

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)cfg->partition_subtype, cfg->partition_label);
    if (!part) {
        part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, cfg->partition_label);
    }
    if (!part) {
        ESP_LOGE(TAG, "Partition '%s' not found", cfg->partition_label);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    if ((part->address & (ESPB_BLOB_MMU_PAGE_SIZE - 1u)) != 0u ||
        (part->size & (ESPB_BLOB_MMU_PAGE_SIZE - 1u)) != 0u ||
        part->size < (ESPB_BLOB_OFF_POOL + ESPB_BLOB_SECTOR_SIZE)) {
        ESP_LOGE(TAG, "Partition '%s' misaligned/too small: addr=0x%08lx size=0x%lx",
                 cfg->partition_label, (unsigned long)part->address, (unsigned long)part->size);
        return ESPB_ERR_VALIDATION_FAILED;
    }

    store->part = part;
    store->cfg = *cfg;

    EspbBlobCatalogEntry *cat_a = (EspbBlobCatalogEntry *)malloc(sizeof(store->catalog));
    EspbBlobCatalogEntry *cat_b = (EspbBlobCatalogEntry *)malloc(sizeof(store->catalog));
    if (!cat_a || !cat_b) {
        free(cat_a);
        free(cat_b);
        memset(store, 0, sizeof(*store));
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    EspbBlobSuperblock sb_a, sb_b;
    const bool ok_a = load_sb_and_cat(store, 0u, &sb_a, cat_a);
    const bool ok_b = load_sb_and_cat(store, 1u, &sb_b, cat_b);

    if (ok_a && (!ok_b || sb_a.generation >= sb_b.generation)) {
        store->sb = sb_a;
        store->sb_slot = 0u;
        memcpy(store->catalog, cat_a, sizeof(store->catalog));
        if (ok_b) {
            memcpy(store->backup_catalog, cat_b, sizeof(store->backup_catalog));
            store->backup_catalog_count = sb_b.catalog_count;
        }
    } else if (ok_b) {
        store->sb = sb_b;
        store->sb_slot = 1u;
        memcpy(store->catalog, cat_b, sizeof(store->catalog));
        if (ok_a) {
            memcpy(store->backup_catalog, cat_a, sizeof(store->backup_catalog));
            store->backup_catalog_count = sb_a.catalog_count;
        }
    } else {
        ESP_LOGI(TAG, "Blob store '%s' is unformatted/empty; starting at generation 0",
                 cfg->partition_label);
    }

    free(cat_a);
    free(cat_b);
    store->initialized = true;
    ESP_LOGI(TAG, "Blob store '%s' ready: addr=0x%08lx size=0x%lx type=%s gen=%lu cat=%u count=%lu",
             cfg->partition_label,
             (unsigned long)store->part->address,
             (unsigned long)store->part->size,
             (cfg->mmap_type == ESP_PARTITION_MMAP_INST) ? "INST" : "DATA",
             (unsigned long)store->sb.generation,
             (unsigned)store->sb.active_catalog,
             (unsigned long)store->sb.catalog_count);
    return ESPB_OK;
}

void espb_blob_store_deinit(EspbBlobStore *store) {
    if (!store) {
        return;
    }
    for (uint32_t i = 0; i < ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS; ++i) {
        if (store->page_maps[i].map_size != 0u) {
            esp_partition_munmap(store->page_maps[i].handle);
        }
    }
    memset(store, 0, sizeof(*store));
}

EspbResult espb_blob_store_get_info(const EspbBlobStore *store,
                                    uint32_t *out_generation,
                                    uint16_t *out_active_catalog,
                                    uint32_t *out_count) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (out_generation) *out_generation = store->sb.generation;
    if (out_active_catalog) *out_active_catalog = store->sb.active_catalog;
    if (out_count) *out_count = store->sb.catalog_count;
    return ESPB_OK;
}

typedef struct {
    uint32_t start;
    uint32_t end;
} BlobRange;

static int cmp_blob_range(const void *a, const void *b) {
    const BlobRange *ra = (const BlobRange *)a;
    const BlobRange *rb = (const BlobRange *)b;
    if (ra->start != rb->start) {
        return (ra->start < rb->start) ? -1 : 1;
    }
    if (ra->end != rb->end) {
        return (ra->end < rb->end) ? -1 : 1;
    }
    return 0;
}

static uint32_t calc_largest_gap(BlobRange *ranges, uint32_t count,
                                 uint32_t pool_start, uint32_t pool_end,
                                 uint32_t *out_used) {
    if (out_used) {
        *out_used = 0u;
    }
    if (pool_end <= pool_start) {
        return 0u;
    }
    if (count > 1u) {
        qsort(ranges, count, sizeof(ranges[0]), cmp_blob_range);
    }
    uint32_t cursor = pool_start;
    uint32_t used = 0u;
    uint32_t max_gap = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t s = ranges[i].start;
        uint32_t e = ranges[i].end;
        if (e <= pool_start || s >= pool_end || e <= s) {
            continue;
        }
        if (s < pool_start) s = pool_start;
        if (e > pool_end) e = pool_end;
        if (s > cursor) {
            const uint32_t gap = s - cursor;
            if (gap > max_gap) {
                max_gap = gap;
            }
            used += (e - s);
            cursor = e;
        } else if (e > cursor) {
            used += (e - cursor);
            cursor = e;
        }
    }
    if (pool_end > cursor) {
        const uint32_t gap = pool_end - cursor;
        if (gap > max_gap) {
            max_gap = gap;
        }
    }
    if (out_used) {
        *out_used = used;
    }
    return max_gap;
}

EspbResult espb_blob_store_get_space_info(const EspbBlobStore *store,
                                          EspbBlobSpaceInfo *out_space) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!out_space) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_space, 0, sizeof(*out_space));
    const uint32_t part_sz = store->part->size;
    out_space->partition_size = part_sz;
    if (part_sz <= ESPB_BLOB_OFF_POOL) {
        return ESPB_OK;
    }
    const uint32_t pool_start = ESPB_BLOB_OFF_POOL;
    const uint32_t pool_end = part_sz;
    out_space->pool_size = pool_end - pool_start;

    BlobRange cat_ranges[ESPB_BLOB_MAX_ENTRIES];
    uint32_t cat_n = 0u;
    for (uint32_t i = 0u; i < store->sb.catalog_count && cat_n < ESPB_BLOB_MAX_ENTRIES; ++i) {
        const EspbBlobCatalogEntry *e = &store->catalog[i];
        if (e->total_size == 0u || e->data_offset >= pool_end) {
            continue;
        }
        const uint32_t end = (e->total_size > pool_end - e->data_offset)
            ? pool_end : (e->data_offset + e->total_size);
        cat_ranges[cat_n++] = (BlobRange){ .start = e->data_offset, .end = end };
    }
    uint32_t used = 0u;
    out_space->largest_free_block = calc_largest_gap(cat_ranges, cat_n, pool_start, pool_end, &used);
    out_space->used_bytes = used;
    out_space->free_bytes = (used <= out_space->pool_size) ? (out_space->pool_size - used) : 0u;

    BlobRange combined[ESPB_BLOB_MAX_ENTRIES + ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS];
    uint32_t comb_n = 0u;
    for (uint32_t i = 0u; i < cat_n; ++i) {
        combined[comb_n++] = cat_ranges[i];
    }
    uint32_t map_count = 0u;
    for (uint32_t i = 0u; i < ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS; ++i) {
        const EspbBlobActivePageMap *m = &store->page_maps[i];
        if (m->map_size == 0u) {
            continue;
        }
        map_count++;
        if (m->map_offset >= pool_end) {
            continue;
        }
        const uint32_t end = (m->map_size > (size_t)(pool_end - m->map_offset))
            ? pool_end : (m->map_offset + (uint32_t)m->map_size);
        if (comb_n < (uint32_t)(sizeof(combined) / sizeof(combined[0]))) {
            combined[comb_n++] = (BlobRange){ .start = m->map_offset, .end = end };
        }
    }
    out_space->active_map_count = map_count;
    out_space->largest_unmapped_block = calc_largest_gap(combined, comb_n, pool_start, pool_end, NULL);
    return ESPB_OK;
}

EspbResult espb_blob_store_find(const EspbBlobStore *store,
                                uint32_t id,
                                EspbBlobCatalogEntry *out_entry) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    for (uint32_t i = 0; i < store->sb.catalog_count; ++i) {
        if (store->catalog[i].id == id) {
            if (out_entry) {
                *out_entry = store->catalog[i];
            }
            return ESPB_OK;
        }
    }
    return ESPB_ERR_SECTION_NOT_FOUND;
}

EspbResult espb_blob_store_list(const EspbBlobStore *store,
                                EspbBlobCatalogEntry *out_entries,
                                uint32_t max_entries,
                                uint32_t *out_count) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    const uint32_t n = store->sb.catalog_count;
    if (out_count) {
        *out_count = n;
    }
    if (out_entries && max_entries > 0u) {
        const uint32_t copy_n = (n < max_entries) ? n : max_entries;
        memcpy(out_entries, store->catalog, copy_n * sizeof(EspbBlobCatalogEntry));
    }
    return ESPB_OK;
}

EspbResult espb_blob_store_remove(EspbBlobStore *store, uint32_t id) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    EspbBlobCatalogEntry *next_cat = (EspbBlobCatalogEntry *)calloc(
        ESPB_BLOB_MAX_ENTRIES, sizeof(EspbBlobCatalogEntry));
    if (!next_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    uint32_t next_count = 0u;
    bool found = false;
    for (uint32_t i = 0; i < store->sb.catalog_count; ++i) {
        if (store->catalog[i].id == id) {
            found = true;
            continue;
        }
        next_cat[next_count++] = store->catalog[i];
    }
    if (!found) {
        free(next_cat);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    const EspbResult res = commit_catalog(store, next_cat, next_count);
    free(next_cat);
    return res;
}

EspbResult espb_blob_store_read(const EspbBlobStore *store,
                                uint32_t offset,
                                void *out_buf,
                                size_t len) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!out_buf || offset > store->part->size || len > (size_t)(store->part->size - offset)) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    return (esp_partition_read(store->part, offset, out_buf, len) == ESP_OK)
        ? ESPB_OK
        : ESPB_ERR_RUNTIME_ERROR;
}

EspbResult espb_blob_store_write_begin(EspbBlobStore *store,
                                       EspbBlobWriter *writer,
                                       uint32_t id,
                                       uint32_t version,
                                       uint32_t source_crc32,
                                       uint32_t abi_version,
                                       uint32_t instance_hash,
                                       uint32_t flags,
                                       size_t total_size) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!writer || total_size == 0u || total_size > store->part->size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(writer, 0, sizeof(*writer));

    const uint32_t chunk_size = (uint32_t)espb_blob_store_flash_alloc_size(total_size);
    uint32_t data_offset = 0u;
    bool needs_erase = false;
    bool blocked_by_map = false;
    if (!allocate_pool_slot(store, (uint32_t)total_size, chunk_size, &data_offset,
                            &needs_erase, &blocked_by_map)) {
        if (blocked_by_map) {
            ESP_LOGW(TAG, "Store '%s': refusing write for %lu bytes (free space shares active MMU page)",
                     store->cfg.partition_label, (unsigned long)chunk_size);
            return ESPB_ERR_INVALID_STATE;
        }
        ESP_LOGE(TAG, "Store '%s': no free space for %u bytes",
                 store->cfg.partition_label, (unsigned)total_size);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    if (needs_erase) {
        const esp_err_t err = esp_partition_erase_range(store->part, data_offset, chunk_size);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Store '%s': erase 0x%08lx size=0x%lx failed: %d",
                     store->cfg.partition_label,
                     (unsigned long)data_offset, (unsigned long)chunk_size, (int)err);
            return ESPB_ERR_RUNTIME_ERROR;
        }
    }

    writer->store = store;
    writer->id = id;
    writer->version = version;
    writer->source_crc32 = source_crc32;
    writer->abi_version = abi_version;
    writer->instance_hash = instance_hash;
    writer->flags = flags;
    writer->data_offset = data_offset;
    writer->total_size = total_size;
    writer->written = 0u;
    writer->crc_skip_off = 0u;
    writer->crc_skip_len = 0u;
    writer->crc = 0u;
    writer->active = true;
    return ESPB_OK;
}

void espb_blob_store_writer_set_crc_skip(EspbBlobWriter *writer,
                                         size_t skip_off,
                                         size_t skip_len) {
    if (!writer || !writer->active || writer->written != 0u) {
        return;
    }
    writer->crc_skip_off = skip_off;
    writer->crc_skip_len = skip_len;
}

EspbResult espb_blob_store_write_chunk(EspbBlobWriter *writer,
                                       const void *data,
                                       size_t len) {
    if (!writer || !writer->active || !writer->store || !writer->store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (len == 0u) {
        return ESPB_OK;
    }
    if (!data || len > writer->total_size - writer->written) {
        writer->active = false;
        return ESPB_ERR_INVALID_OPERAND;
    }
    const esp_err_t err = esp_partition_write(
        writer->store->part, writer->data_offset + (uint32_t)writer->written, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Store '%s': write 0x%08lx+%u len=%u failed: %d",
                 writer->store->cfg.partition_label,
                 (unsigned long)writer->data_offset, (unsigned)writer->written,
                 (unsigned)len, (int)err);
        writer->active = false;
        return ESPB_ERR_RUNTIME_ERROR;
    }
    writer->crc = crc32_update_with_skip(
        writer->crc, writer->written, (const uint8_t *)data, len,
        writer->crc_skip_off, writer->crc_skip_len);
    writer->written += len;
    return ESPB_OK;
}

EspbResult espb_blob_store_write_zeros(EspbBlobWriter *writer, size_t len) {
    static const uint8_t kZeros[32] = {0};
    while (len > 0u) {
        const size_t n = (len > sizeof(kZeros)) ? sizeof(kZeros) : len;
        const EspbResult res = espb_blob_store_write_chunk(writer, kZeros, n);
        if (res != ESPB_OK) {
            return res;
        }
        len -= n;
    }
    return ESPB_OK;
}

EspbResult espb_blob_store_write_commit(EspbBlobWriter *writer,
                                        uint32_t expected_crc32,
                                        uint32_t *out_data_offset) {
    if (!writer || !writer->active || !writer->store || !writer->store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    writer->active = false;
    EspbBlobStore *store = writer->store;
    if (writer->written != writer->total_size) {
        ESP_LOGE(TAG, "Store '%s': incomplete write %u/%u for id=0x%08lx",
                 store->cfg.partition_label,
                 (unsigned)writer->written, (unsigned)writer->total_size,
                 (unsigned long)writer->id);
        return ESPB_ERR_VALIDATION_FAILED;
    }
    if (expected_crc32 != 0u && writer->crc != expected_crc32) {
        ESP_LOGE(TAG, "Store '%s': CRC mismatch id=0x%08lx expected=0x%08lx got=0x%08lx",
                 store->cfg.partition_label, (unsigned long)writer->id,
                 (unsigned long)expected_crc32, (unsigned long)writer->crc);
        return ESPB_ERR_VALIDATION_FAILED;
    }
    uint32_t flash_crc = 0u;
    if (!espb_blob_store_calc_flash_crc32(store, writer->data_offset, writer->total_size,
                                          writer->crc_skip_off, writer->crc_skip_len,
                                          &flash_crc) ||
        flash_crc != writer->crc) {
        ESP_LOGE(TAG, "Store '%s': flash readback CRC mismatch expected=0x%08lx got=0x%08lx",
                 store->cfg.partition_label,
                 (unsigned long)writer->crc, (unsigned long)flash_crc);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    EspbBlobCatalogEntry *next_cat = (EspbBlobCatalogEntry *)malloc(sizeof(store->catalog));
    if (!next_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memcpy(next_cat, store->catalog, sizeof(store->catalog));
    uint32_t next_count = store->sb.catalog_count;
    int32_t replace_idx = -1;
    for (uint32_t i = 0; i < next_count; ++i) {
        if (next_cat[i].id == writer->id) {
            replace_idx = (int32_t)i;
            break;
        }
    }
    if (replace_idx < 0) {
        if (next_count >= ESPB_BLOB_MAX_ENTRIES) {
            free(next_cat);
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        replace_idx = (int32_t)next_count;
        next_count++;
    }

    EspbBlobCatalogEntry *e = &next_cat[replace_idx];
    e->id = writer->id;
    e->version = writer->version;
    e->source_crc32 = (writer->source_crc32 != 0u) ? writer->source_crc32 : writer->crc;
    e->data_offset = writer->data_offset;
    e->total_size = (uint32_t)writer->total_size;
    e->abi_version = writer->abi_version;
    e->instance_hash = writer->instance_hash;
    e->flags = writer->flags;
    e->mod_crc32 = writer->crc;

    const EspbResult res = commit_catalog(store, next_cat, next_count);
    free(next_cat);
    if (res != ESPB_OK) {
        return res;
    }
    if (out_data_offset) {
        *out_data_offset = writer->data_offset;
    }
    return ESPB_OK;
}

void espb_blob_store_write_abort(EspbBlobWriter *writer) {
    if (!writer) {
        return;
    }
    memset(writer, 0, sizeof(*writer));
}

EspbResult espb_blob_store_write_blob(EspbBlobStore *store,
                                      uint32_t id,
                                      uint32_t version,
                                      uint32_t source_crc32,
                                      uint32_t abi_version,
                                      uint32_t instance_hash,
                                      uint32_t flags,
                                      const void *data,
                                      size_t size,
                                      uint32_t expected_crc32,
                                      uint32_t *out_data_offset) {
    if (!data || size == 0u) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    EspbBlobWriter w;
    EspbResult res = espb_blob_store_write_begin(
        store, &w, id, version, source_crc32, abi_version, instance_hash, flags, size);
    if (res != ESPB_OK) {
        return res;
    }
    res = espb_blob_store_write_chunk(&w, data, size);
    if (res != ESPB_OK) {
        espb_blob_store_write_abort(&w);
        return res;
    }
    return espb_blob_store_write_commit(&w, expected_crc32, out_data_offset);
}

EspbResult espb_blob_store_map_entry(EspbBlobStore *store,
                                     const EspbBlobCatalogEntry *entry,
                                     EspbBlobMapHandle *out_handle) {
    if (!store || !store->initialized || !store->part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!entry || !out_handle) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_handle, 0, sizeof(*out_handle));
    out_handle->page_map_slot = -1;

    if ((entry->data_offset % ESPB_BLOB_OBJECT_ALIGN) != 0u ||
        entry->data_offset < ESPB_BLOB_OFF_POOL ||
        entry->data_offset >= store->part->size ||
        entry->total_size == 0u ||
        (size_t)entry->total_size > (size_t)(store->part->size - entry->data_offset)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }

    const uint32_t map_offset = entry->data_offset & ~(ESPB_BLOB_MMU_PAGE_SIZE - 1u);
    const uint32_t page_delta = entry->data_offset - map_offset;
    if ((size_t)page_delta + (size_t)entry->total_size > (size_t)UINT32_MAX) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    const size_t map_size = align_up_u32(page_delta + entry->total_size, ESPB_BLOB_MMU_PAGE_SIZE);
    if (map_offset > store->part->size || map_size > (size_t)(store->part->size - map_offset)) {
        ESP_LOGE(TAG, "Store '%s': map range out of partition off=0x%lx map_off=0x%lx map_size=0x%lx part=0x%lx",
                 store->cfg.partition_label,
                 (unsigned long)entry->data_offset, (unsigned long)map_offset,
                 (unsigned long)map_size, (unsigned long)store->part->size);
        return ESPB_ERR_VALIDATION_FAILED;
    }

    const uint8_t *map_base = NULL;
    const int page_slot = acquire_shared_page_map(store, map_offset, map_size, &map_base);
    if (page_slot < 0 || !map_base) {
        return ESPB_ERR_MEMORY_ALLOC;
    }

    out_handle->mmap_handle = store->page_maps[page_slot].handle;
    out_handle->mapped_base = map_base + page_delta;
    out_handle->mapped_size = entry->total_size;
    out_handle->page_map_slot = (int32_t)page_slot;
    out_handle->id = entry->id;
    out_handle->version = entry->version;
    out_handle->source_crc32 = entry->source_crc32;
    out_handle->mod_crc32 = entry->mod_crc32;
    out_handle->flags = entry->flags;
    out_handle->is_mapped = true;
    return ESPB_OK;
}

EspbResult espb_blob_store_map(EspbBlobStore *store,
                               uint32_t id,
                               EspbBlobMapHandle *out_handle) {
    EspbBlobCatalogEntry entry;
    EspbResult res = espb_blob_store_find(store, id, &entry);
    if (res != ESPB_OK) {
        return res;
    }
    return espb_blob_store_map_entry(store, &entry, out_handle);
}

void espb_blob_store_unmap(EspbBlobStore *store, EspbBlobMapHandle *handle) {
    if (!handle || !handle->is_mapped) {
        return;
    }
    if (handle->page_map_slot >= 0) {
        release_shared_page_map(store, handle->page_map_slot);
    } else {
        esp_partition_munmap(handle->mmap_handle);
    }
    memset(handle, 0, sizeof(*handle));
    handle->page_map_slot = -1;
}

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

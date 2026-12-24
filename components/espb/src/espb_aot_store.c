/*
 * espb component - Power-fail-safe A/B AOT Flash Store & XIP Loader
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

static const esp_partition_t *s_part = NULL;
static EspbAotSuperblock s_sb;
static uint32_t s_sb_slot = 0; /* 0 = SB_A, 1 = SB_B */
static EspbAotCatalogEntry s_catalog[ESPB_AOT_MAX_MODULES];
/* Keep the previous valid A/B generation protected until its metadata slot is replaced. */
static EspbAotCatalogEntry s_backup_catalog[ESPB_AOT_MAX_MODULES];
static uint32_t s_backup_catalog_count = 0u;

#ifndef ESPB_AOT_MAX_ACTIVE_PAGE_MAPS
#define ESPB_AOT_MAX_ACTIVE_PAGE_MAPS 32u
#endif

/*
 * Active MMU page-span mappings shared by XIP-loaded AOT modules.
 * spi_flash_mmap() returns a non-owning handle (list_num=0) when a requested
 * physical span is enclosed in an existing mapping, so unloading the owner
 * unmaps the page under the other users. We reuse any active entry that
 * fully contains the requested 64-KiB-aligned span under our own refcount,
 * and munmap only when the last user unloads. Cross-page objects that only
 * partially overlap an existing span fall through to esp_partition_mmap().
 */
typedef struct {
    uint32_t map_offset;                /* partition-relative 64-KiB-aligned offset */
    size_t map_size;                    /* non-zero when slot is active */
    const uint8_t *map_base;            /* virtual base corresponding to map_offset */
    esp_partition_mmap_handle_t handle; /* owning mmap handle */
    uint32_t ref_count;
} EspbAotActivePageMap;

static EspbAotActivePageMap s_page_maps[ESPB_AOT_MAX_ACTIVE_PAGE_MAPS];

static int acquire_shared_page_map(uint32_t map_offset, size_t map_size, const uint8_t **out_base) {
    if (!out_base || map_size == 0u || (map_offset % ESPB_AOT_MMU_PAGE_SIZE) != 0u ||
        (map_size % ESPB_AOT_MMU_PAGE_SIZE) != 0u) {
        return -1;
    }
    /* Prefer the smallest already-mapped span that contains the request. */
    int best = -1;
    for (uint32_t i = 0; i < ESPB_AOT_MAX_ACTIVE_PAGE_MAPS; ++i) {
        const EspbAotActivePageMap *m = &s_page_maps[i];
        if (m->map_size == 0u) {
            continue;
        }
        if (m->map_offset <= map_offset &&
            map_size <= m->map_size &&
            (size_t)(map_offset - m->map_offset) <= (m->map_size - map_size)) {
            if (best < 0 || m->map_size < s_page_maps[best].map_size) {
                best = (int)i;
            }
        }
    }
    if (best >= 0) {
        EspbAotActivePageMap *m = &s_page_maps[best];
        ++m->ref_count;
        /* Virtual address corresponding to the REQUESTED map_offset. */
        *out_base = m->map_base + (map_offset - m->map_offset);
        return best;
    }

    int free_slot = -1;
    for (uint32_t i = 0; i < ESPB_AOT_MAX_ACTIVE_PAGE_MAPS; ++i) {
        if (s_page_maps[i].map_size == 0u) {
            free_slot = (int)i;
            break;
        }
    }
    if (free_slot < 0) {
        ESP_LOGE(TAG, "No free shared XIP page-map slots (max=%u)", (unsigned)ESPB_AOT_MAX_ACTIVE_PAGE_MAPS);
        return -1;
    }

    const void *map_ptr = NULL;
    esp_partition_mmap_handle_t handle = 0;
    const esp_err_t err = esp_partition_mmap(s_part, map_offset, map_size,
                                             ESP_PARTITION_MMAP_INST, &map_ptr, &handle);
    if (err != ESP_OK || !map_ptr) {
        ESP_LOGE(TAG, "esp_partition_mmap(INST) failed: %d", (int)err);
        return -1;
    }

    EspbAotActivePageMap *m = &s_page_maps[free_slot];
    m->map_offset = map_offset;
    m->map_size = map_size;
    m->map_base = (const uint8_t *)map_ptr;
    m->handle = handle;
    m->ref_count = 1u;
    *out_base = m->map_base;
    return free_slot;
}

static void release_shared_page_map(int32_t slot) {
    if (slot < 0 || slot >= (int32_t)ESPB_AOT_MAX_ACTIVE_PAGE_MAPS) {
        return;
    }
    EspbAotActivePageMap *m = &s_page_maps[slot];
    if (m->map_size == 0u || m->ref_count == 0u) {
        return;
    }
    --m->ref_count;
    if (m->ref_count == 0u) {
        esp_partition_munmap(m->handle);
        memset(m, 0, sizeof(*m));
    }
}

static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static uint32_t sb_offset_for_slot(uint32_t slot) {
    return (slot == 0u) ? ESPB_AOT_OFF_SB_A : ESPB_AOT_OFF_SB_B;
}

static uint32_t cat_offset_for_slot(uint32_t slot) {
    return (slot == 0u) ? ESPB_AOT_OFF_CAT_A : ESPB_AOT_OFF_CAT_B;
}

static uint32_t calc_sb_crc(const EspbAotSuperblock *sb) {
    return esp_rom_crc32_le(0, (const uint8_t *)sb, offsetof(EspbAotSuperblock, sb_crc32));
}

static uint32_t calc_cat_crc(const EspbAotCatalogEntry *cat, uint32_t count) {
    if (count == 0u) {
        return 0u;
    }
    return esp_rom_crc32_le(0, (const uint8_t *)cat, count * sizeof(EspbAotCatalogEntry));
}

uint32_t espb_aot_calc_bytes_crc32(const uint8_t *data, size_t size) {
    if (!data || size == 0u) {
        return 0u;
    }
    return esp_rom_crc32_le(0, data, size);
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

static bool calc_flash_module_crc32(uint32_t flash_off, size_t obj_size, uint32_t *out_crc) {
    if (!s_part || obj_size < sizeof(EspbAotModuleHeader) || !out_crc) {
        return false;
    }
    uint8_t buf[256];
    const size_t crc_off = offsetof(EspbAotModuleHeader, mod_crc32);
    const size_t crc_end = crc_off + sizeof(uint32_t);
    uint32_t crc = 0u;
    size_t pos = 0u;

    while (pos < obj_size) {
        size_t chunk = obj_size - pos;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        if (esp_partition_read(s_part, flash_off + (uint32_t)pos, buf, chunk) != ESP_OK) {
            return false;
        }
        /* Zero out mod_crc32 bytes when covered by this chunk. */
        if (pos < crc_end && pos + chunk > crc_off) {
            size_t z0 = (crc_off > pos) ? (crc_off - pos) : 0u;
            size_t z1 = (crc_end < pos + chunk) ? (crc_end - pos) : chunk;
            memset(buf + z0, 0, z1 - z0);
        }
        crc = esp_rom_crc32_le(crc, buf, chunk);
        pos += chunk;
    }
    *out_crc = crc;
    return true;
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

static bool load_sb_and_cat(uint32_t slot, EspbAotSuperblock *out_sb, EspbAotCatalogEntry *out_cat) {
    EspbAotSuperblock sb;
    if (esp_partition_read(s_part, sb_offset_for_slot(slot), &sb, sizeof(sb)) != ESP_OK) {
        return false;
    }
    if (sb.magic != ESPB_AOT_MAGIC_SB ||
        sb.format_version != ESPB_AOT_FMT_VER ||
        sb.active_catalog > 1u ||
        sb.catalog_count > ESPB_AOT_MAX_MODULES ||
        sb.generation == 0u) {
        return false;
    }
    if (sb.sb_crc32 != calc_sb_crc(&sb)) {
        ESP_LOGW(TAG, "Superblock slot %u CRC mismatch", (unsigned)slot);
        return false;
    }
    memset(out_cat, 0, sizeof(EspbAotCatalogEntry) * ESPB_AOT_MAX_MODULES);
    if (sb.catalog_count > 0u) {
        if (esp_partition_read(s_part,
                               cat_offset_for_slot(sb.active_catalog),
                               out_cat,
                               sb.catalog_count * sizeof(EspbAotCatalogEntry)) != ESP_OK) {
            return false;
        }
    }
    if (sb.catalog_crc32 != calc_cat_crc(out_cat, sb.catalog_count)) {
        ESP_LOGW(TAG, "Catalog slot %u CRC mismatch for SB %u",
                 (unsigned)sb.active_catalog, (unsigned)slot);
        return false;
    }
    *out_sb = sb;
    return true;
}

/* Return true if any 64-KiB MMU page covering [off, off + len) is currently mapped. */
static bool page_has_active_mapping(uint32_t off, uint32_t len) {
    if (len == 0u) {
        return false;
    }
    const uint32_t page_start = off & ~(ESPB_AOT_MMU_PAGE_SIZE - 1u);
    const uint32_t page_end_off = off + (len - 1u);
    if (page_end_off < off) {
        return true;
    }
    const uint32_t last_page = page_end_off & ~(ESPB_AOT_MMU_PAGE_SIZE - 1u);
    const uint32_t span_len = (last_page - page_start) + ESPB_AOT_MMU_PAGE_SIZE;
    for (uint32_t i = 0; i < ESPB_AOT_MAX_ACTIVE_PAGE_MAPS; ++i) {
        const EspbAotActivePageMap *m = &s_page_maps[i];
        if (m->map_size == 0u) {
            continue;
        }
        const uint32_t m_len = (uint32_t)m->map_size;
        const bool overlaps = (page_start < m->map_offset)
            ? ((m->map_offset - page_start) < span_len)
            : ((page_start - m->map_offset) < m_len);
        if (overlaps) {
            return true;
        }
    }
    return false;
}

static bool ranges_overlap_u32(uint32_t a0, uint32_t alen, uint32_t b0, uint32_t blen) {
    if (alen == 0u || blen == 0u) {
        return false;
    }
    /* Overflow-free half-open interval overlap check: [a0,a0+alen) vs [b0,b0+blen). */
    return (a0 < b0) ? ((b0 - a0) < alen) : ((a0 - b0) < blen);
}

/*
 * Allocate append-only space in the pool.
 *
 * Objects are 16-byte aligned and may share erase sectors. Existing bytes are
 * never overwritten: first-fit searches for an erased byte range. If no erased
 * range is available, a wholly unreferenced sector run may be erased and reused.
 * This makes sector sharing safe without requiring read/modify/erase of a sector
 * that still contains a committed module. Replaced objects remain stale until
 * their containing sectors become wholly unreferenced and can be reclaimed.
 */
#define ESPB_AOT_OBJECT_ALIGN 16u

static bool flash_range_is_erased(uint32_t off, uint32_t len) {
    uint8_t buf[128];
    while (len != 0u) {
        const uint32_t chunk = (len > sizeof(buf)) ? (uint32_t)sizeof(buf) : len;
        if (esp_partition_read(s_part, off, buf, chunk) != ESP_OK) {
            return false;
        }
        for (uint32_t i = 0; i < chunk; ++i) {
            if (buf[i] != 0xFFu) {
                return false;
            }
        }
        off += chunk;
        len -= chunk;
    }
    return true;
}

static bool range_overlaps_catalog(uint32_t off, uint32_t len) {
    for (uint32_t i = 0; i < s_sb.catalog_count; ++i) {
        if (ranges_overlap_u32(off, len, s_catalog[i].data_offset, s_catalog[i].total_size)) return true;
    }
    /* A still-valid previous superblock may be used for recovery after a torn commit. */
    for (uint32_t i = 0; i < s_backup_catalog_count; ++i) {
        if (ranges_overlap_u32(off, len, s_backup_catalog[i].data_offset, s_backup_catalog[i].total_size)) return true;
    }
    return false;
}

static bool allocate_pool_slot(uint32_t obj_size,
                               uint32_t chunk_size,
                               uint32_t *out_offset,
                               bool *out_needs_erase,
                               bool *out_blocked_by_active_map) {
    if (out_blocked_by_active_map) *out_blocked_by_active_map = false;
    if (!s_part || !out_offset || !out_needs_erase || obj_size == 0u ||
        chunk_size == 0u || (chunk_size % ESPB_AOT_SECTOR_SIZE) != 0u ||
        s_part->size <= ESPB_AOT_OFF_POOL ||
        obj_size > s_part->size - ESPB_AOT_OFF_POOL) {
        return false;
    }

    bool saw_mapped_free = false;
    const uint32_t last_obj_off = s_part->size - obj_size;
    for (uint32_t off = align_up_u32(ESPB_AOT_OFF_POOL, ESPB_AOT_OBJECT_ALIGN);
         off <= last_obj_off; off += ESPB_AOT_OBJECT_ALIGN) {
        bool overlap = false;
        uint32_t skip_to = off + ESPB_AOT_OBJECT_ALIGN;
        for (uint32_t i = 0; i < s_sb.catalog_count; ++i) {
            const EspbAotCatalogEntry *e = &s_catalog[i];
            if (ranges_overlap_u32(off, obj_size, e->data_offset, e->total_size)) {
                overlap = true;
                const uint32_t e_end = e->data_offset + e->total_size;
                if (e_end > skip_to) skip_to = align_up_u32(e_end, ESPB_AOT_OBJECT_ALIGN);
            }
        }
        if (overlap) {
            off = skip_to - ESPB_AOT_OBJECT_ALIGN;
            continue;
        }
        if (page_has_active_mapping(off, obj_size)) {
            saw_mapped_free = true;
            continue;
        }
        if (flash_range_is_erased(off, obj_size)) {
            *out_offset = off;
            *out_needs_erase = false;
            return true;
        }
    }

    /* Reclaim dirty sectors only when no committed object touches the run. */
    if (chunk_size <= s_part->size - ESPB_AOT_OFF_POOL) {
        const uint32_t last_sector_off = s_part->size - chunk_size;
        for (uint32_t off = ESPB_AOT_OFF_POOL; off <= last_sector_off;
             off += ESPB_AOT_SECTOR_SIZE) {
            if (range_overlaps_catalog(off, chunk_size)) continue;
            if (page_has_active_mapping(off, chunk_size)) {
                saw_mapped_free = true;
                continue;
            }
            *out_offset = off;
            *out_needs_erase = true;
            return true;
        }
    }
    if (out_blocked_by_active_map) *out_blocked_by_active_map = saw_mapped_free;
    return false;
}

static EspbResult commit_catalog(const EspbAotCatalogEntry *new_cat, uint32_t new_count) {
    if (new_count > ESPB_AOT_MAX_MODULES) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    const uint32_t next_cat_slot = (s_sb.generation == 0u) ? 0u : (s_sb.active_catalog ^ 1u);
    const uint32_t next_sb_slot  = (s_sb.generation == 0u) ? 0u : (s_sb_slot ^ 1u);
    const uint32_t next_gen      = s_sb.generation + 1u;

    const uint32_t cat_off = cat_offset_for_slot(next_cat_slot);
    esp_err_t err = esp_partition_erase_range(s_part, cat_off, ESPB_AOT_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase catalog slot %u failed: %d", (unsigned)next_cat_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    if (new_count > 0u) {
        err = esp_partition_write(s_part, cat_off, new_cat, new_count * sizeof(EspbAotCatalogEntry));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "write catalog slot %u failed: %d", (unsigned)next_cat_slot, (int)err);
            return ESPB_ERR_RUNTIME_ERROR;
        }
    }

    EspbAotSuperblock next_sb;
    memset(&next_sb, 0, sizeof(next_sb));
    next_sb.magic = ESPB_AOT_MAGIC_SB;
    next_sb.format_version = ESPB_AOT_FMT_VER;
    next_sb.active_catalog = (uint16_t)next_cat_slot;
    next_sb.generation = next_gen;
    next_sb.catalog_count = new_count;
    next_sb.catalog_crc32 = calc_cat_crc(new_cat, new_count);
    next_sb.sb_crc32 = calc_sb_crc(&next_sb);

    const uint32_t sb_off = sb_offset_for_slot(next_sb_slot);
    err = esp_partition_erase_range(s_part, sb_off, ESPB_AOT_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase superblock slot %u failed: %d", (unsigned)next_sb_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }
    err = esp_partition_write(s_part, sb_off, &next_sb, sizeof(next_sb));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write superblock slot %u failed: %d", (unsigned)next_sb_slot, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    /* Read back and verify commit before updating RAM state. */
    EspbAotSuperblock verify_sb;
    EspbAotCatalogEntry *verify_cat = (EspbAotCatalogEntry *)malloc(sizeof(s_catalog));
    if (!verify_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    if (!load_sb_and_cat(next_sb_slot, &verify_sb, verify_cat) || verify_sb.generation != next_gen) {
        free(verify_cat);
        ESP_LOGE(TAG, "commit readback verification failed");
        return ESPB_ERR_RUNTIME_ERROR;
    }

    /* The former active generation remains the valid rollback copy after commit. */
    memcpy(s_backup_catalog, s_catalog, sizeof(s_backup_catalog));
    s_backup_catalog_count = s_sb.catalog_count;
    s_sb = verify_sb;
    s_sb_slot = next_sb_slot;
    memcpy(s_catalog, verify_cat, sizeof(s_catalog));
    free(verify_cat);
    return ESPB_OK;
}

EspbResult espb_aot_store_init(const char *partition_label) {
    const char *label = (partition_label && partition_label[0]) ? partition_label : ESPB_AOT_PARTITION_LABEL;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESPB_AOT_PARTITION_SUBTYPE, label);
    if (!s_part) {
        ESP_LOGE(TAG, "AOT partition '%s' (data,0x%02x) not found", label, (unsigned)ESPB_AOT_PARTITION_SUBTYPE);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    if ((s_part->address & (ESPB_AOT_MMU_PAGE_SIZE - 1u)) != 0u ||
        (s_part->size & (ESPB_AOT_MMU_PAGE_SIZE - 1u)) != 0u ||
        s_part->size < (ESPB_AOT_OFF_POOL + ESPB_AOT_STORE_ALLOC_ALIGN)) {
        ESP_LOGE(TAG, "AOT partition addr=0x%08lx size=0x%lx is not 64 KB aligned or too small",
                 (unsigned long)s_part->address, (unsigned long)s_part->size);
        s_part = NULL;
        return ESPB_ERR_INVALID_STATE;
    }

    EspbAotSuperblock sb_a, sb_b;
    EspbAotCatalogEntry *cat_a = (EspbAotCatalogEntry *)malloc(sizeof(s_catalog));
    EspbAotCatalogEntry *cat_b = (EspbAotCatalogEntry *)malloc(sizeof(s_catalog));
    if (!cat_a || !cat_b) {
        free(cat_a);
        free(cat_b);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    const bool ok_a = load_sb_and_cat(0u, &sb_a, cat_a);
    const bool ok_b = load_sb_and_cat(1u, &sb_b, cat_b);

    memset(&s_sb, 0, sizeof(s_sb));
    memset(s_catalog, 0, sizeof(s_catalog));
    memset(s_backup_catalog, 0, sizeof(s_backup_catalog));
    s_backup_catalog_count = 0u;
    s_sb_slot = 0u;

    if (ok_a && (!ok_b || sb_a.generation >= sb_b.generation)) {
        s_sb = sb_a;
        s_sb_slot = 0u;
        memcpy(s_catalog, cat_a, sizeof(s_catalog));
        if (ok_b) {
            memcpy(s_backup_catalog, cat_b, sizeof(s_backup_catalog));
            s_backup_catalog_count = sb_b.catalog_count;
        }
    } else if (ok_b) {
        s_sb = sb_b;
        s_sb_slot = 1u;
        memcpy(s_catalog, cat_b, sizeof(s_catalog));
        if (ok_a) {
            memcpy(s_backup_catalog, cat_a, sizeof(s_backup_catalog));
            s_backup_catalog_count = sb_a.catalog_count;
        }
    } else {
        ESP_LOGI(TAG, "AOT store '%s' is unformatted/empty; starting at generation 0", label);
    }
    free(cat_a);
    free(cat_b);

    ESP_LOGI(TAG, "AOT store '%s' ready: addr=0x%08lx size=0x%lx gen=%lu cat=%u count=%lu",
             label,
             (unsigned long)s_part->address,
             (unsigned long)s_part->size,
             (unsigned long)s_sb.generation,
             (unsigned)s_sb.active_catalog,
             (unsigned long)s_sb.catalog_count);
    return ESPB_OK;
}

EspbResult espb_aot_store_get_info(uint32_t *out_generation, uint16_t *out_active_catalog, uint32_t *out_count) {
    if (!s_part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (out_generation) *out_generation = s_sb.generation;
    if (out_active_catalog) *out_active_catalog = s_sb.active_catalog;
    if (out_count) *out_count = s_sb.catalog_count;
    return ESPB_OK;
}

EspbResult espb_aot_store_find(uint32_t module_id, EspbAotCatalogEntry *out_entry) {
    if (!s_part) {
        return ESPB_ERR_INVALID_STATE;
    }
    for (uint32_t i = 0; i < s_sb.catalog_count; ++i) {
        if (s_catalog[i].module_id == module_id) {
            if (out_entry) {
                *out_entry = s_catalog[i];
            }
            return ESPB_OK;
        }
    }
    return ESPB_ERR_SECTION_NOT_FOUND;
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

static esp_err_t flash_write_zeros(uint32_t offset, size_t len) {
    static const uint8_t kZeros[32] = {0};
    while (len > 0u) {
        const size_t n = (len > sizeof(kZeros)) ? sizeof(kZeros) : len;
        esp_err_t err = esp_partition_write(s_part, offset, kZeros, n);
        if (err != ESP_OK) {
            return err;
        }
        offset += (uint32_t)n;
        len -= n;
    }
    return ESP_OK;
}

static EspbResult verify_and_commit_module_slot(uint32_t module_id,
                                                uint32_t module_version,
                                                uint32_t source_crc32,
                                                uint32_t flags,
                                                const EspbAotModuleHeader *hdr,
                                                uint32_t data_offset,
                                                size_t obj_size,
                                                uint32_t *out_data_offset) {
    uint32_t flash_crc = 0u;
    if (!calc_flash_module_crc32(data_offset, obj_size, &flash_crc) || flash_crc != hdr->mod_crc32) {
        ESP_LOGE(TAG, "Flash readback CRC mismatch: expected=0x%08lx got=0x%08lx",
                 (unsigned long)hdr->mod_crc32, (unsigned long)flash_crc);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    EspbAotCatalogEntry *next_cat = (EspbAotCatalogEntry *)malloc(sizeof(s_catalog));
    if (!next_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memcpy(next_cat, s_catalog, sizeof(s_catalog));
    uint32_t next_count = s_sb.catalog_count;
    int32_t replace_idx = -1;
    for (uint32_t i = 0; i < next_count; ++i) {
        if (next_cat[i].module_id == module_id) {
            replace_idx = (int32_t)i;
            break;
        }
    }
    if (replace_idx < 0) {
        if (next_count >= ESPB_AOT_MAX_MODULES) {
            free(next_cat);
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        replace_idx = (int32_t)next_count;
        next_count++;
    }

    EspbAotCatalogEntry *e = &next_cat[replace_idx];
    e->module_id = module_id;
    e->module_version = module_version;
    e->source_crc32 = (source_crc32 != 0u) ? source_crc32 : hdr->source_crc32;
    e->data_offset = data_offset;
    e->total_size = (uint32_t)obj_size;
    e->abi_version = ESPB_AOT_GOT_VER;
    e->instance_hash = espb_aot_instance_layout_hash();
    e->flags = flags;
    e->mod_crc32 = hdr->mod_crc32;

    EspbResult res = commit_catalog(next_cat, next_count);
    free(next_cat);
    if (res != ESPB_OK) {
        return res;
    }
    if (out_data_offset) {
        *out_data_offset = data_offset;
    }
    return ESPB_OK;
}

EspbResult espb_aot_store_write_module_ex(uint32_t module_id,
                                          uint32_t module_version,
                                          uint32_t source_crc32,
                                          uint32_t flags,
                                          const uint8_t *obj,
                                          size_t obj_size,
                                          uint32_t *out_data_offset) {
    if (!s_part) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!obj || obj_size < sizeof(EspbAotModuleHeader) || obj_size > s_part->size) {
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

    const uint32_t chunk_size = (uint32_t)espb_aot_store_flash_alloc_size(obj_size);
    uint32_t data_offset = 0u;
    bool needs_erase = false;
    bool blocked_by_map = false;
    if (!allocate_pool_slot((uint32_t)obj_size, chunk_size, &data_offset,
                            &needs_erase, &blocked_by_map)) {
        if (blocked_by_map) {
            ESP_LOGW(TAG, "Refusing write for %lu bytes: free sectors share an active XIP page",
                     (unsigned long)chunk_size);
            return ESPB_ERR_INVALID_STATE;
        }
        ESP_LOGE(TAG, "No free 4 KB-sector extent in espb_aot for %lu bytes", (unsigned long)chunk_size);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    esp_err_t err = ESP_OK;
    if (needs_erase) {
        err = esp_partition_erase_range(s_part, data_offset, chunk_size);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "erase module extent 0x%08lx size=0x%lx failed: %d",
                     (unsigned long)data_offset, (unsigned long)chunk_size, (int)err);
            return ESPB_ERR_RUNTIME_ERROR;
        }
    }
    err = esp_partition_write(s_part, data_offset, obj, obj_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write module extent 0x%08lx size=%u failed: %d",
                 (unsigned long)data_offset, (unsigned)obj_size, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    return verify_and_commit_module_slot(
        module_id, module_version, source_crc32, flags, &hdr, data_offset, obj_size, out_data_offset);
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
    if (!s_part) {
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
    if (obj_size < sizeof(EspbAotModuleHeader) || obj_size > s_part->size) {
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

    const uint32_t chunk_size = (uint32_t)espb_aot_store_flash_alloc_size(obj_size);
    uint32_t data_offset = 0u;
    bool needs_erase = false;
    bool blocked_by_map = false;
    if (!allocate_pool_slot((uint32_t)obj_size, chunk_size, &data_offset,
                            &needs_erase, &blocked_by_map)) {
        if (blocked_by_map) {
            ESP_LOGW(TAG, "Refusing write for %lu bytes: free sectors share an active XIP page",
                     (unsigned long)chunk_size);
            return ESPB_ERR_INVALID_STATE;
        }
        ESP_LOGE(TAG, "No free 4 KB-sector extent in espb_aot for %lu bytes", (unsigned long)chunk_size);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    esp_err_t err = ESP_OK;
    if (needs_erase) {
        err = esp_partition_erase_range(s_part, data_offset, chunk_size);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "erase module extent 0x%08lx size=0x%lx failed: %d",
                     (unsigned long)data_offset, (unsigned long)chunk_size, (int)err);
            return ESPB_ERR_RUNTIME_ERROR;
        }
    }
    err = esp_partition_write(s_part, data_offset, &local_hdr, sizeof(local_hdr));
    if (err == ESP_OK) {
        err = flash_write_zeros(data_offset + (uint32_t)sizeof(local_hdr),
                                (size_t)local_hdr.code_offset - sizeof(local_hdr));
    }
    if (err == ESP_OK && code_bytes > 0u) {
        err = esp_partition_write(s_part, data_offset + local_hdr.code_offset, code_buf, code_bytes);
    }
    if (err == ESP_OK) {
        err = flash_write_zeros(data_offset + local_hdr.code_offset + (uint32_t)code_bytes,
                                (size_t)local_hdr.func_table_off - ((size_t)local_hdr.code_offset + code_bytes));
    }
    if (err == ESP_OK && func_bytes > 0u) {
        err = esp_partition_write(s_part, data_offset + local_hdr.func_table_off, descs, func_bytes);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write module parts 0x%08lx size=%u failed: %d",
                 (unsigned long)data_offset, (unsigned)obj_size, (int)err);
        return ESPB_ERR_RUNTIME_ERROR;
    }

    return verify_and_commit_module_slot(
        module_id, module_version, source_crc32, flags, &local_hdr, data_offset, obj_size, out_data_offset);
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
    if (!s_part) {
        return ESPB_ERR_INVALID_STATE;
    }
    int32_t idx = -1;
    for (uint32_t i = 0; i < s_sb.catalog_count; ++i) {
        if (s_catalog[i].module_id == module_id) {
            idx = (int32_t)i;
            break;
        }
    }
    if (idx < 0) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }

    EspbAotCatalogEntry *next_cat = (EspbAotCatalogEntry *)calloc(ESPB_AOT_MAX_MODULES, sizeof(EspbAotCatalogEntry));
    if (!next_cat) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    uint32_t out = 0u;
    for (uint32_t i = 0; i < s_sb.catalog_count; ++i) {
        if ((int32_t)i == idx) continue;
        next_cat[out++] = s_catalog[i];
    }
    EspbResult res = commit_catalog(next_cat, out);
    free(next_cat);
    return res;
}

EspbResult espb_aot_load_module_xip_ex(EspbInstance *instance,
                                       uint32_t module_id,
                                       uint32_t expected_version,
                                       uint32_t expected_source_crc32,
                                       EspbAotModuleHandle *out_handle) {
    if (!s_part || !espb_aot_got_is_initialized()) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (!instance || !instance->module || !out_handle) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_handle, 0, sizeof(*out_handle));

    EspbAotCatalogEntry entry;
    EspbResult res = espb_aot_store_find(module_id, &entry);
    if (res != ESPB_OK) {
        return res;
    }
    if (expected_version != 0u && entry.module_version != expected_version) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if (expected_source_crc32 != 0u && entry.source_crc32 != expected_source_crc32) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if (entry.abi_version != ESPB_AOT_GOT_VER ||
        entry.instance_hash != espb_aot_instance_layout_hash()) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    if ((entry.data_offset % 16u) != 0u ||
        entry.data_offset < ESPB_AOT_OFF_POOL ||
        entry.data_offset >= s_part->size ||
        entry.total_size < sizeof(EspbAotModuleHeader) ||
        (size_t)entry.total_size > (size_t)(s_part->size - entry.data_offset)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }

    /* Validate header, CRC32, and func descriptors via esp_partition_read()
     * (byte-safe on Xtensa; avoids unaligned loads from IROM INST mappings). */
    EspbAotModuleHeader hdr;
    if (esp_partition_read(s_part, entry.data_offset, &hdr, sizeof(hdr)) != ESP_OK) {
        return ESPB_ERR_RUNTIME_ERROR;
    }
    if (!validate_module_header(&hdr, entry.total_size)) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    if (expected_source_crc32 != 0u && hdr.source_crc32 != 0u &&
        hdr.source_crc32 != expected_source_crc32) {
        return ESPB_ERR_UNSUPPORTED_VERSION;
    }
    uint32_t flash_crc = 0u;
    if (!calc_flash_module_crc32(entry.data_offset, entry.total_size, &flash_crc) ||
        flash_crc != entry.mod_crc32 || flash_crc != hdr.mod_crc32) {
        ESP_LOGE(TAG, "AOT module 0x%08lx CRC mismatch on load", (unsigned long)module_id);
        return ESPB_ERR_VALIDATION_FAILED;
    }

    EspbAotFuncDesc *descs = NULL;
    if (hdr.func_count > 0u) {
        descs = (EspbAotFuncDesc *)malloc(hdr.func_count * sizeof(EspbAotFuncDesc));
        if (!descs) {
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        if (esp_partition_read(s_part,
                               entry.data_offset + hdr.func_table_off,
                               descs,
                               hdr.func_count * sizeof(EspbAotFuncDesc)) != ESP_OK) {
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

    /* Round down to the containing 64-KiB MMU page; objects are 16-byte aligned. */
    const uint32_t map_offset = entry.data_offset & ~(ESPB_AOT_MMU_PAGE_SIZE - 1u);
    const uint32_t page_delta = entry.data_offset - map_offset;
    if ((size_t)page_delta + (size_t)entry.total_size > (size_t)UINT32_MAX) {
        free(descs);
        return ESPB_ERR_VALIDATION_FAILED;
    }
    const size_t map_size = align_up_u32(page_delta + entry.total_size, ESPB_AOT_MMU_PAGE_SIZE);
    if (map_offset > s_part->size || map_size > (size_t)(s_part->size - map_offset)) {
        free(descs);
        ESP_LOGE(TAG, "XIP map range out of partition: off=0x%lx map_off=0x%lx map_size=0x%lx part=0x%lx",
                 (unsigned long)entry.data_offset, (unsigned long)map_offset,
                 (unsigned long)map_size, (unsigned long)s_part->size);
        return ESPB_ERR_VALIDATION_FAILED;
    }
    const uint8_t *map_base = NULL;
    const int page_slot = acquire_shared_page_map(map_offset, map_size, &map_base);
    if (page_slot < 0 || !map_base) {
        free(descs);
        return ESPB_ERR_MEMORY_ALLOC;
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

    const uint8_t *xip = map_base + page_delta;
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

    /* Ensure the JIT dispatcher enters XIP-bound functions even when the source
     * .espb module had zero HOT flags (jit_hot_function_count == 0). */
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
    out_handle->mmap_handle = s_page_maps[page_slot].handle;
    out_handle->page_map_slot = (int32_t)page_slot;
    out_handle->mapped_base = xip;
    out_handle->mapped_size = entry.total_size;
    out_handle->module_id = entry.module_id;
    out_handle->module_version = entry.module_version;
    out_handle->source_crc32 = entry.source_crc32;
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

    if (handle->page_map_slot >= 0) {
        release_shared_page_map(handle->page_map_slot);
    } else {
        esp_partition_munmap(handle->mmap_handle);
    }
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

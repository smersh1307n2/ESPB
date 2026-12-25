/*
 * espb component - Power-fail-safe A/B packed Flash blob store.
 *
 * Shared storage engine for both:
 *   - espb_src (subtype 0x41, magic "ESRC", ESP_PARTITION_MMAP_DATA):
 *       verified .espb source modules and manager manifest (all modes).
 *   - espb_aot (subtype 0x40, magic "EAOT", ESP_PARTITION_MMAP_INST):
 *       derived AOT XIP machine-code cache (CONFIG_ESPB_ENABLE_AOT=y).
 *
 * Compiled only when CONFIG_ESPB_ENABLE_BLOB_STORE=y or CONFIG_ESPB_ENABLE_AOT=y.
 */
#pragma once

#include "sdkconfig.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "espb_interpreter_common_types.h"
#include "esp_partition.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_BLOB_SECTOR_SIZE           0x1000u   /* 4 KiB flash erase sector */
#define ESPB_BLOB_MMU_PAGE_SIZE         0x10000u  /* 64 KiB MMU alignment */
#define ESPB_BLOB_OBJECT_ALIGN          16u       /* packed append-only object alignment */

#define ESPB_BLOB_OFF_SB_A              0x0000u
#define ESPB_BLOB_OFF_SB_B              0x1000u
#define ESPB_BLOB_OFF_CAT_A             0x2000u
#define ESPB_BLOB_OFF_CAT_B             0x3000u
#define ESPB_BLOB_OFF_POOL              0x4000u

#define ESPB_BLOB_MAX_ENTRIES           64u
#ifndef ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS
#define ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS  32u
#endif

/* Standard espb_src partition parameters (used across INTERP / JIT / BOTH / AOT). */
#define ESPB_SRC_PARTITION_LABEL        "espb_src"
#define ESPB_SRC_PARTITION_SUBTYPE      0x41u
#define ESPB_SRC_MAGIC_SB               0x43525345u /* "ESRC" */
#define ESPB_SRC_FMT_VER                1u

/* On-flash superblock layout (matches legacy espb_aot v3 layout byte-for-byte). */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t format_version;
    uint16_t active_catalog; /* 0 = A, 1 = B */
    uint32_t generation;     /* monotonic counter */
    uint32_t catalog_count;  /* valid entries in active catalog */
    uint32_t catalog_crc32;  /* CRC32 over catalog_count * sizeof(EspbBlobCatalogEntry) */
    uint32_t sb_crc32;       /* CRC32 of header bytes before sb_crc32 */
} EspbBlobSuperblock;

/* On-flash catalog entry layout (matches legacy espb_aot v3 layout byte-for-byte). */
typedef struct __attribute__((packed)) {
    uint32_t id;             /* module_id or reserved system blob id */
    uint32_t version;
    uint32_t source_crc32;   /* optional source .espb CRC32 (0 if unspecified) */
    uint32_t data_offset;    /* 16-byte aligned offset inside partition */
    uint32_t total_size;     /* full object byte length */
    uint32_t abi_version;    /* optional ABI version (0 for raw blobs) */
    uint32_t instance_hash;  /* optional layout hash (0 for raw blobs) */
    uint32_t flags;
    uint32_t mod_crc32;      /* CRC32 of stored object (with optional skip range zeroed) */
} EspbBlobCatalogEntry;

typedef struct {
    const char *partition_label;
    uint8_t partition_subtype;
    uint32_t magic_sb;
    uint16_t format_version;
    esp_partition_mmap_memory_t mmap_type; /* ESP_PARTITION_MMAP_DATA or _INST */
} EspbBlobStoreConfig;

typedef struct {
    uint32_t map_offset;                /* partition-relative 64-KiB-aligned offset */
    size_t map_size;                    /* non-zero when slot is active */
    const uint8_t *map_base;            /* virtual base corresponding to map_offset */
    esp_partition_mmap_handle_t handle; /* owning mmap handle */
    uint32_t ref_count;
} EspbBlobActivePageMap;

typedef struct {
    const esp_partition_t *part;
    EspbBlobStoreConfig cfg;
    EspbBlobSuperblock sb;
    uint32_t sb_slot; /* 0 = SB_A, 1 = SB_B */
    EspbBlobCatalogEntry catalog[ESPB_BLOB_MAX_ENTRIES];
    /* Retain previous valid A/B generation so recovery stays intact until replaced. */
    EspbBlobCatalogEntry backup_catalog[ESPB_BLOB_MAX_ENTRIES];
    uint32_t backup_catalog_count;
    EspbBlobActivePageMap page_maps[ESPB_BLOB_MAX_ACTIVE_PAGE_MAPS];
    bool initialized;
} EspbBlobStore;

typedef struct {
    esp_partition_mmap_handle_t mmap_handle;
    const uint8_t *mapped_base; /* Object start inside the MMU mapping */
    size_t mapped_size;         /* Object byte span (entry.total_size) */
    int32_t page_map_slot;      /* Shared page-map ref slot (-1 if unowned/invalid) */
    uint32_t id;
    uint32_t version;
    uint32_t source_crc32;
    uint32_t mod_crc32;
    uint32_t flags;
    bool is_mapped;
} EspbBlobMapHandle;

typedef struct {
    EspbBlobStore *store;
    uint32_t id;
    uint32_t version;
    uint32_t source_crc32;
    uint32_t abi_version;
    uint32_t instance_hash;
    uint32_t flags;
    uint32_t data_offset;
    size_t total_size;
    size_t written;
    size_t crc_skip_off;  /* Optional byte range treated as zero during CRC32 */
    size_t crc_skip_len;
    uint32_t crc;
    bool active;
} EspbBlobWriter;

static inline size_t espb_blob_store_flash_alloc_size(size_t obj_size) {
    return (obj_size + (ESPB_BLOB_SECTOR_SIZE - 1u)) &
           ~(size_t)(ESPB_BLOB_SECTOR_SIZE - 1u);
}

uint32_t espb_blob_calc_bytes_crc32(const uint8_t *data, size_t size);

EspbResult espb_blob_store_init(EspbBlobStore *store, const EspbBlobStoreConfig *cfg);
void espb_blob_store_deinit(EspbBlobStore *store);
typedef struct {
    uint32_t partition_size;
    uint32_t pool_size;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t largest_free_block;       /* Largest catalog-free contiguous gap */
    uint32_t largest_unmapped_block;   /* Largest gap outside active MMU page maps */
    uint32_t active_map_count;
} EspbBlobSpaceInfo;

EspbResult espb_blob_store_get_info(const EspbBlobStore *store,
                                    uint32_t *out_generation,
                                    uint16_t *out_active_catalog,
                                    uint32_t *out_count);
EspbResult espb_blob_store_get_space_info(const EspbBlobStore *store,
                                          EspbBlobSpaceInfo *out_space);
EspbResult espb_blob_store_find(const EspbBlobStore *store,
                                uint32_t id,
                                EspbBlobCatalogEntry *out_entry);
EspbResult espb_blob_store_list(const EspbBlobStore *store,
                                EspbBlobCatalogEntry *out_entries,
                                uint32_t max_entries,
                                uint32_t *out_count);
EspbResult espb_blob_store_remove(EspbBlobStore *store, uint32_t id);

bool espb_blob_store_page_has_active_mapping(const EspbBlobStore *store,
                                             uint32_t off,
                                             uint32_t len);
EspbResult espb_blob_store_read(const EspbBlobStore *store,
                                uint32_t offset,
                                void *out_buf,
                                size_t len);

/* Streaming power-fail-safe write API (works for WiFi/BLE/UART chunks). */
EspbResult espb_blob_store_write_begin(EspbBlobStore *store,
                                       EspbBlobWriter *writer,
                                       uint32_t id,
                                       uint32_t version,
                                       uint32_t source_crc32,
                                       uint32_t abi_version,
                                       uint32_t instance_hash,
                                       uint32_t flags,
                                       size_t total_size);
void espb_blob_store_writer_set_crc_skip(EspbBlobWriter *writer,
                                         size_t skip_off,
                                         size_t skip_len);
EspbResult espb_blob_store_write_chunk(EspbBlobWriter *writer,
                                       const void *data,
                                       size_t len);
EspbResult espb_blob_store_write_zeros(EspbBlobWriter *writer, size_t len);
EspbResult espb_blob_store_write_commit(EspbBlobWriter *writer,
                                        uint32_t expected_crc32,
                                        uint32_t *out_data_offset);
void espb_blob_store_write_abort(EspbBlobWriter *writer);

/* One-shot convenience wrapper over begin + chunk + commit. */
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
                                      uint32_t *out_data_offset);

/* Shared refcounted 64-KiB MMU mapping (DATA or INST per store config). */
EspbResult espb_blob_store_map_entry(EspbBlobStore *store,
                                     const EspbBlobCatalogEntry *entry,
                                     EspbBlobMapHandle *out_handle);
EspbResult espb_blob_store_map(EspbBlobStore *store,
                               uint32_t id,
                               EspbBlobMapHandle *out_handle);
void espb_blob_store_unmap(EspbBlobStore *store, EspbBlobMapHandle *handle);

/* Shared helper to verify CRC32 directly from Flash (with optional zeroed range). */
bool espb_blob_store_calc_flash_crc32(const EspbBlobStore *store,
                                      uint32_t flash_off,
                                      size_t obj_size,
                                      size_t crc_skip_off,
                                      size_t crc_skip_len,
                                      uint32_t *out_crc);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

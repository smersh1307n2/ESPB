/*
 * espb_manager component - Unified module facade over espb_src (MMAP_DATA)
 * and optional espb_aot (Flash XIP).
 *
 * Provides:
 *   - Transport-agnostic streaming module ingestion (WiFi/BLE/UART/SD/etc.)
 *   - Persistent A/B manifest inside espb_src (execution order, roles, policies,
 *     dependencies, boot-loop quarantine) with zero NVS/filesystem dependency
 *   - Zero-copy MMAP_DATA execution across INTERP, JIT, BOTH, and AOT modes
 *   - Resident module slots with future-ready inter-module export invocation
 *   - Recursive mutex serialization + optional worker task command queue
 *
 * Compiled only when CONFIG_ESPB_ENABLE_BLOB_STORE=y or CONFIG_ESPB_ENABLE_AOT=y.
 */
#pragma once

#include "sdkconfig.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "espb_blob_store.h"
#include "espb_interpreter.h"
#include "espb_contract.h"
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
#include "espb_aot.h"
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_MGR_MANIFEST_BLOB_ID       0xFFFFFFF0u
#define ESPB_MGR_MANIFEST_MAGIC         0x464E4D45u /* "EMNF" */
#define ESPB_MGR_MANIFEST_VERSION       1u
#define ESPB_MGR_MAX_MANIFEST_ENTRIES   32u
#define ESPB_MGR_MAX_ACTIVE_SLOTS       8u
#define ESPB_MGR_MAX_DEPS               4u
#define ESPB_MGR_NAME_LEN               32u

typedef enum {
    ESPB_MGR_ROLE_ONESHOT  = 0, /* Execute entry and unload immediately */
    ESPB_MGR_ROLE_RESIDENT = 1, /* Keep loaded for repeated export calls */
} EspbMgrModuleRole;

typedef enum {
    ESPB_MGR_EXEC_AUTO                = 0, /* AOT XIP when enabled, else JIT/INTERP */
    ESPB_MGR_EXEC_INTERP              = 1, /* Force interpreter (when built) */
    ESPB_MGR_EXEC_JIT                 = 2, /* Force RAM/IRAM JIT (when built) */
    ESPB_MGR_EXEC_AOT_XIP_ONLY        = 3, /* Reuse existing AOT XIP only */
    ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE = 4, /* Always recompile into espb_aot */
} EspbMgrExecPolicy;

typedef enum {
    ESPB_MGR_SRC_MMAP_ZERO_COPY = 0, /* Map .espb from espb_src via MMAP_DATA */
    ESPB_MGR_SRC_RAM_COPY       = 1, /* Read .espb into temporary heap buffer */
} EspbMgrSourceMode;

typedef enum {
    ESPB_MGR_FLAG_ENABLED    = (1u << 0),
    ESPB_MGR_FLAG_AUTO_START = (1u << 1),
    ESPB_MGR_FLAG_QUARANTINE = (1u << 2),
} EspbMgrEntryFlags;

typedef struct __attribute__((packed)) {
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;
    uint16_t order;
    uint8_t  role;              /* EspbMgrModuleRole */
    uint8_t  exec_policy;       /* EspbMgrExecPolicy */
    uint8_t  source_mode;       /* EspbMgrSourceMode */
    uint8_t  flags;             /* EspbMgrEntryFlags */
    uint8_t  boot_attempts;
    uint8_t  max_boot_attempts; /* 0 = disable quarantine tracking */
    uint32_t depends_on[ESPB_MGR_MAX_DEPS];
    char     entry_name[ESPB_MGR_NAME_LEN];
    char     deinit_name[ESPB_MGR_NAME_LEN];
} EspbMgrManifestEntry;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    EspbMgrManifestEntry entries[ESPB_MGR_MAX_MANIFEST_ENTRIES];
    uint32_t manifest_crc32;
} EspbMgrManifest;

typedef struct {
    const char *src_partition_label; /* NULL -> ESPB_SRC_PARTITION_LABEL */
    const char *aot_partition_label; /* NULL -> ESPB_AOT_PARTITION_LABEL */
    bool enable_aot_store;
    bool auto_create_task;
    uint32_t task_stack_bytes;       /* 0 -> 8192 */
    UBaseType_t task_priority;       /* 0 -> tskIDLE_PRIORITY + 2 */
    uint32_t queue_depth;            /* 0 -> 8 */
} EspbMgrConfig;

typedef struct {
    EspbBlobWriter writer;
    uint8_t header_prefix[4];
    size_t header_prefix_len;
    bool active;
    bool is_valid_espb_magic;
} EspbMgrUpload;

typedef enum {
    ESPB_MGR_SLOT_NONE = 0,
    ESPB_MGR_SLOT_STANDARD, /* Direct zero-copy MMAP_DATA / RAM_COPY */
    ESPB_MGR_SLOT_AOT,      /* Managed via EspbAotRuntimeModule */
} EspbMgrSlotKind;

typedef struct {
    bool in_use;
    EspbMgrSlotKind kind;
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;
    uint8_t role;
    uint8_t exec_policy;
    uint8_t source_mode;
    char deinit_name[ESPB_MGR_NAME_LEN];

    /* Opt-in contract & outbound bindings (NULL = empty, 0 bytes overhead). */
    EspbContract *contract;
    void *contract_bindings;

    /* Standard (INTERP / JIT / BOTH) state */
    EspbModule *module;
    EspbInstance *instance;
    EspbBlobMapHandle src_map;
    uint8_t *ram_copy;
    size_t ram_copy_size;

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    /* Kept in-slot because aot_rt.source.ctx points here until unload. */
    EspbAotBlobStoreSourceCtx aot_blob_ctx;
    EspbAotMemorySourceCtx aot_mem_ctx;
    EspbAotRuntimeModule aot_rt;
#endif
} EspbMgrActiveSlot;

struct EspbManager {
    EspbBlobStore src_store;
    EspbMgrManifest manifest;
    EspbMgrActiveSlot slots[ESPB_MGR_MAX_ACTIVE_SLOTS];
    SemaphoreHandle_t lock; /* Recursive mutex */
    QueueHandle_t cmd_queue;
    TaskHandle_t worker_task;
    volatile bool worker_stop;
    uint32_t contract_gen_seq;
    uint32_t contract_sub_seq;
    bool aot_ready;
    bool initialized;
};

EspbMgrConfig espb_mgr_default_config(void);
EspbResult espb_mgr_init(EspbManager *mgr, const EspbMgrConfig *cfg);
void espb_mgr_deinit(EspbManager *mgr);

/* Transport-agnostic streaming ingestion into espb_src. */
EspbResult espb_mgr_upload_begin(EspbManager *mgr,
                                 EspbMgrUpload *upload,
                                 uint32_t module_id,
                                 uint32_t module_version,
                                 size_t total_size,
                                 uint32_t flags);
EspbResult espb_mgr_upload_chunk(EspbManager *mgr,
                                 EspbMgrUpload *upload,
                                 const void *data,
                                 size_t len);
EspbResult espb_mgr_upload_commit(EspbManager *mgr,
                                  EspbMgrUpload *upload,
                                  uint32_t expected_crc32,
                                  uint32_t *out_crc32);
void espb_mgr_upload_abort(EspbManager *mgr, EspbMgrUpload *upload);

/* One-shot ingestion convenience helper. */
EspbResult espb_mgr_put_module(EspbManager *mgr,
                               uint32_t module_id,
                               uint32_t module_version,
                               const void *data,
                               size_t size,
                               uint32_t expected_crc32,
                               uint32_t *out_crc32);

/* Persistent manifest management (stored inside espb_src). */
EspbResult espb_mgr_get_manifest(EspbManager *mgr, EspbMgrManifest *out_manifest);
EspbResult espb_mgr_set_manifest(EspbManager *mgr, const EspbMgrManifest *manifest);
EspbResult espb_mgr_upsert_entry(EspbManager *mgr, const EspbMgrManifestEntry *entry);
EspbResult espb_mgr_remove_module(EspbManager *mgr, uint32_t module_id, bool remove_aot_cache);

/* Lifecycle & execution API. */
EspbResult espb_mgr_run_module(EspbManager *mgr,
                               uint32_t module_id,
                               const Value *args,
                               uint32_t num_args,
                               Value *out_result);
EspbResult espb_mgr_run_sequence(EspbManager *mgr, uint32_t *out_executed_count);
EspbResult espb_mgr_call_export(EspbManager *mgr,
                                uint32_t module_id,
                                const char *func_name,
                                const Value *args,
                                uint32_t num_args,
                                Value *results);
EspbResult espb_mgr_stop_module(EspbManager *mgr, uint32_t module_id);
EspbResult espb_mgr_stop_all(EspbManager *mgr);
uint32_t espb_mgr_get_active_count(EspbManager *mgr);

/* Async worker queue helpers (for WiFi/BLE/UART callbacks). */
EspbResult espb_mgr_enqueue_run_sequence(EspbManager *mgr, TickType_t wait_ticks);
EspbResult espb_mgr_enqueue_run_module(EspbManager *mgr, uint32_t module_id, TickType_t wait_ticks);
EspbResult espb_mgr_enqueue_stop_all(EspbManager *mgr, TickType_t wait_ticks);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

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
#ifndef ESPB_MGR_MAX_MANIFEST_ENTRIES
#define ESPB_MGR_MAX_MANIFEST_ENTRIES   32u
#endif
#define ESPB_MGR_MAX_ACTIVE_SLOTS       8u
#define ESPB_MGR_MAX_DEPS               4u
#define ESPB_MGR_NAME_LEN               32u
#define ESPB_MGR_DEFAULT_STOP_TIMEOUT_MS 2000u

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
    uint32_t stop_timeout_ms;        /* 0 -> ESPB_MGR_DEFAULT_STOP_TIMEOUT_MS */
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
    uint8_t role_unused_pad;
    uint8_t exec_policy;
    uint8_t source_mode;
    uint8_t is_ephemeral_ram;
    uint32_t depends_on[ESPB_MGR_MAX_DEPS];
    char deinit_name[ESPB_MGR_NAME_LEN];

    /* Cooperative shutdown & live background-worker tracking (atomic). */
    uint32_t slot_gen;
    uint32_t stop_requested;
    uint32_t stop_reason;
    uint32_t worker_count;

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
    SemaphoreHandle_t worker_done;
    uint32_t contract_gen_seq;
    uint32_t contract_sub_seq;
    uint32_t slot_gen_seq;
    uint32_t stop_timeout_ms;
    bool aot_ready;
    bool initialized;
    bool shutting_down; /* Reject new work while deinit drains resident workers. */
    bool deinit_in_progress; /* Serializes teardown/retry against concurrent init/deinit. */
    uint32_t queue_submitters; /* In-flight producers; protects cmd_queue lifetime without holding mgr lock. */
};

EspbMgrConfig espb_mgr_default_config(void);
EspbResult espb_mgr_init(EspbManager *mgr, const EspbMgrConfig *cfg);
/* If workers miss the drain timeout, deinit retains manager/slot resources and
 * leaves initialized true. Call again after all registered workers have left. */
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
/* Build-time & runtime capability flags reported to local/remote callers. */
typedef enum {
    ESPB_MGR_CAP_EXEC_INTERP      = (1u << 0),
    ESPB_MGR_CAP_EXEC_JIT         = (1u << 1),
    ESPB_MGR_CAP_EXEC_AOT_XIP     = (1u << 2),
    ESPB_MGR_CAP_EXEC_AOT_COMPILE = (1u << 3),
} EspbMgrExecCaps;

typedef enum {
    ESPB_MGR_CAP_SRC_FLASH_MMAP   = (1u << 0),
    ESPB_MGR_CAP_SRC_FLASH_RAM    = (1u << 1),
    ESPB_MGR_CAP_SRC_RAM_EPHEM    = (1u << 2),
    ESPB_MGR_CAP_SRC_AOT_FROM_RAM = (1u << 3),
} EspbMgrSrcCaps;

typedef enum {
    ESPB_MGR_CAP_FEAT_CONTRACTS     = (1u << 0),
    ESPB_MGR_CAP_FEAT_CONTRACT_HOST = (1u << 1),
    ESPB_MGR_CAP_FEAT_QUARANTINE    = (1u << 2),
    ESPB_MGR_CAP_FEAT_ASYNC_QUEUE   = (1u << 3),
    ESPB_MGR_CAP_FEAT_CTL_PROTOCOL  = (1u << 4),
} EspbMgrFeatCaps;

typedef struct {
    uint32_t exec_caps;             /* EspbMgrExecCaps */
    uint32_t src_caps;              /* EspbMgrSrcCaps */
    uint32_t feat_caps;             /* EspbMgrFeatCaps */
    uint32_t max_manifest_entries;
    uint32_t max_active_slots;
    uint32_t max_deps;
    uint32_t max_chunk_size;        /* Hint for transport chunking */
    uint32_t max_ram_module_size;   /* Configured RAM upload limit (0 = heap-limited) */
    uint32_t aot_layout_hash;       /* 0 when AOT is unavailable */
    uint32_t active_count;
    uint32_t free_heap_bytes;
    EspbBlobSpaceInfo src_space;
    EspbBlobSpaceInfo aot_space;    /* Zeroed when AOT store is unavailable */
} EspbMgrCapabilities;

/* Merged presence flags for espb_mgr_list_modules(). */
typedef enum {
    ESPB_MGR_MOD_IN_SRC_STORE   = (1u << 0),
    ESPB_MGR_MOD_IN_MANIFEST    = (1u << 1),
    ESPB_MGR_MOD_IS_ACTIVE      = (1u << 2),
    ESPB_MGR_MOD_IS_EPHEMERAL   = (1u << 3),
    ESPB_MGR_MOD_HAS_AOT_CACHE  = (1u << 4),
} EspbMgrModulePresence;

typedef struct {
    uint32_t module_id;
    uint32_t module_version;
    uint32_t source_crc32;
    uint32_t source_size;
    uint16_t order;
    uint8_t  role;
    uint8_t  exec_policy;
    uint8_t  source_mode;
    uint8_t  flags;
    uint8_t  boot_attempts;
    uint8_t  max_boot_attempts;
    uint8_t  presence_flags;        /* EspbMgrModulePresence */
    uint8_t  active_kind;           /* EspbMgrSlotKind */
    uint16_t reserved;
    uint32_t active_refcount;
    uint32_t depends_on[ESPB_MGR_MAX_DEPS];
    char     entry_name[ESPB_MGR_NAME_LEN];
    char     deinit_name[ESPB_MGR_NAME_LEN];
} EspbMgrModuleStatus;

/* Descriptor for running/loading an .espb directly from RAM (no espb_src write). */
typedef struct {
    uint32_t module_id;
    uint32_t module_version;
    uint32_t expected_crc32;        /* 0 = skip CRC comparison */
    uint8_t  role;                  /* EspbMgrModuleRole (ONESHOT or RESIDENT) */
    uint8_t  exec_policy;           /* EspbMgrExecPolicy */
    uint32_t depends_on[ESPB_MGR_MAX_DEPS];
    const char *entry_name;         /* Optional entry export to invoke */
    const char *deinit_name;        /* Optional deinit export for RESIDENT stop */
    const uint8_t *data;
    size_t size;
} EspbMgrMemorySpec;

/* Reason passed to cooperative stop hooks (espb_c_*_stop_reason / ESPB_CONTRACT_SLOT_STOP). */
typedef enum {
    ESPB_MGR_STOP_REASON_NONE   = 0,
    ESPB_MGR_STOP_REASON_STOP   = 1, /* Normal stop / stop_all / activate_set */
    ESPB_MGR_STOP_REASON_UPDATE = 2, /* Replaced via switch_module() */
    ESPB_MGR_STOP_REASON_REMOVE = 3, /* Removed from Flash/RAM */
    ESPB_MGR_STOP_REASON_DEINIT = 4, /* Manager shutting down */
} EspbMgrStopReason;

/* Transition flags for switch_module / activate_set / stop_ex / remove_ex. */
typedef enum {
    ESPB_MGR_TRANS_PERSIST     = (1u << 0), /* Update ENABLED/AUTO_START in manifest */
    ESPB_MGR_TRANS_ROLLBACK    = (1u << 1), /* Attempt to restore stopped module(s) on failure */
    ESPB_MGR_TRANS_CASCADE     = (1u << 2), /* Stop active dependents in reverse order first */
    ESPB_MGR_TRANS_STOP_OTHERS = (1u << 3), /* activate_set: stop active modules not in target set */
} EspbMgrTransitionFlags;

/* Structured outcome report for transactional switch_module_ex / activate_set_ex. */
typedef struct {
    EspbResult orig_result;       /* Original operation error (ESPB_OK on success) */
    EspbResult rollback_error;    /* First rollback error (ESPB_OK if rollback succeeded or unused) */
    uint32_t   failed_module_id;  /* Module whose stop/start failed (0 if not applicable) */
    uint32_t   started_count;
    uint32_t   stopped_count;
    uint32_t   restored_count;
    uint32_t   active_count;      /* Live active modules after transaction/rollback */
    uint32_t   active_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
    bool       rollback_attempted;
    bool       rollback_ok;
} EspbMgrTransReport;

/* Inspection & capability discovery API. */
bool espb_mgr_exec_mode_supported(EspbManager *mgr, uint8_t exec_policy);
EspbResult espb_mgr_get_capabilities(EspbManager *mgr, EspbMgrCapabilities *out_caps);
EspbResult espb_mgr_list_modules(EspbManager *mgr,
                                 EspbMgrModuleStatus *out_items,
                                 uint32_t max_items,
                                 uint32_t *out_count);

EspbResult espb_mgr_upsert_entry(EspbManager *mgr, const EspbMgrManifestEntry *entry);
EspbResult espb_mgr_set_module_flags(EspbManager *mgr,
                                     uint32_t module_id,
                                     uint8_t set_mask,
                                     uint8_t clear_mask);
EspbResult espb_mgr_remove_module_ex(EspbManager *mgr,
                                     uint32_t module_id,
                                     bool remove_aot_cache,
                                     uint32_t trans_flags);
EspbResult espb_mgr_remove_module(EspbManager *mgr, uint32_t module_id, bool remove_aot_cache);

/* Ephemeral RAM execution (script ONESHOT or full RESIDENT with contracts/deps). */
EspbResult espb_mgr_run_memory(EspbManager *mgr,
                               const EspbMgrMemorySpec *spec,
                               const Value *args,
                               uint32_t num_args,
                               Value *out_result);

/* Lifecycle, switching & execution API. */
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
EspbResult espb_mgr_stop_module_ex(EspbManager *mgr, uint32_t module_id, uint32_t trans_flags);
EspbResult espb_mgr_stop_module(EspbManager *mgr, uint32_t module_id);
EspbResult espb_mgr_stop_all(EspbManager *mgr);
EspbResult espb_mgr_switch_module_ex(EspbManager *mgr,
                                     uint32_t old_module_id,
                                     uint32_t new_module_id,
                                     uint32_t trans_flags,
                                     const Value *args,
                                     uint32_t num_args,
                                     Value *out_result,
                                     EspbMgrTransReport *out_report);
EspbResult espb_mgr_switch_module(EspbManager *mgr,
                                  uint32_t old_module_id,
                                  uint32_t new_module_id,
                                  uint32_t trans_flags,
                                  const Value *args,
                                  uint32_t num_args,
                                  Value *out_result);
EspbResult espb_mgr_activate_set_ex(EspbManager *mgr,
                                    const uint32_t *target_ids,
                                    uint32_t target_count,
                                    uint32_t trans_flags,
                                    uint32_t *out_started,
                                    uint32_t *out_stopped,
                                    EspbMgrTransReport *out_report);
EspbResult espb_mgr_activate_set(EspbManager *mgr,
                                 const uint32_t *target_ids,
                                 uint32_t target_count,
                                 uint32_t trans_flags,
                                 uint32_t *out_started,
                                 uint32_t *out_stopped);
uint32_t espb_mgr_get_active_count(EspbManager *mgr);

/* Async worker queue helpers (for WiFi/BLE/UART callbacks). */
EspbResult espb_mgr_enqueue_run_sequence(EspbManager *mgr, TickType_t wait_ticks);
EspbResult espb_mgr_enqueue_run_module(EspbManager *mgr, uint32_t module_id, TickType_t wait_ticks);
EspbResult espb_mgr_enqueue_stop_all(EspbManager *mgr, TickType_t wait_ticks);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

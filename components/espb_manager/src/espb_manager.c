/*
 * espb_manager component - Unified module facade implementation.
 * Compiled only when CONFIG_ESPB_ENABLE_BLOB_STORE=y or CONFIG_ESPB_ENABLE_AOT=y.
 */
#include "espb_manager.h"
#include "espb_contract_host.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "espb_interpreter_parser.h"
#include "espb_interpreter_runtime.h"
#include "espb_jit_dispatcher.h"
#if defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED
#include "espb_jit_precompile.h"
#endif

#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_manager";

typedef enum {
    MGR_CMD_RUN_SEQUENCE = 1,
    MGR_CMD_RUN_MODULE   = 2,
    MGR_CMD_STOP_ALL     = 3,
    MGR_CMD_EXIT         = 4,
} EspbMgrCmdType;

typedef struct {
    EspbMgrCmdType type;
    uint32_t module_id;
} EspbMgrCmd;

static void mgr_lock(EspbManager *mgr) {
    if (mgr && mgr->lock) {
        xSemaphoreTakeRecursive(mgr->lock, portMAX_DELAY);
    }
}

static void mgr_unlock(EspbManager *mgr) {
    if (mgr && mgr->lock) {
        xSemaphoreGiveRecursive(mgr->lock);
    }
}

static bool mgr_is_shutting_down(const EspbManager *mgr) {
    return mgr && __atomic_load_n(&mgr->shutting_down, __ATOMIC_ACQUIRE);
}

static uint32_t calc_manifest_crc(const EspbMgrManifest *m) {
    return esp_rom_crc32_le(0, (const uint8_t *)m, offsetof(EspbMgrManifest, manifest_crc32));
}

static void init_empty_manifest(EspbMgrManifest *m) {
    memset(m, 0, sizeof(*m));
    m->magic = ESPB_MGR_MANIFEST_MAGIC;
    m->version = ESPB_MGR_MANIFEST_VERSION;
    m->count = 0u;
    m->manifest_crc32 = calc_manifest_crc(m);
}

static bool validate_manifest(const EspbMgrManifest *m) {
    if (!m) {
        return false;
    }
    if (m->magic != ESPB_MGR_MANIFEST_MAGIC ||
        m->version != ESPB_MGR_MANIFEST_VERSION ||
        m->count > ESPB_MGR_MAX_MANIFEST_ENTRIES) {
        return false;
    }
    return (m->manifest_crc32 == calc_manifest_crc(m));
}

static EspbResult load_manifest_locked(EspbManager *mgr) {
    EspbBlobCatalogEntry entry;
    EspbResult res = espb_blob_store_find(&mgr->src_store, ESPB_MGR_MANIFEST_BLOB_ID, &entry);
    if (res == ESPB_ERR_SECTION_NOT_FOUND) {
        init_empty_manifest(&mgr->manifest);
        return ESPB_OK;
    }
    if (res != ESPB_OK) {
        init_empty_manifest(&mgr->manifest);
        return res;
    }
    if (entry.total_size != sizeof(EspbMgrManifest)) {
        ESP_LOGW(TAG, "Manifest size mismatch (%lu != %u); resetting in RAM",
                 (unsigned long)entry.total_size, (unsigned)sizeof(EspbMgrManifest));
        init_empty_manifest(&mgr->manifest);
        return ESPB_OK;
    }
    EspbMgrManifest *tmp = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
    if (!tmp) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    res = espb_blob_store_read(&mgr->src_store, entry.data_offset, tmp, sizeof(*tmp));
    if (res == ESPB_OK && validate_manifest(tmp)) {
        mgr->manifest = *tmp;
        free(tmp);
        return ESPB_OK;
    }
    free(tmp);
    ESP_LOGW(TAG, "Stored manifest CRC/magic invalid; starting with empty manifest");
    init_empty_manifest(&mgr->manifest);
    return ESPB_OK;
}

static EspbResult save_manifest_locked(EspbManager *mgr, const EspbMgrManifest *m) {
    if (!m || m->count > ESPB_MGR_MAX_MANIFEST_ENTRIES) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    EspbMgrManifest *copy = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
    if (!copy) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    *copy = *m;
    copy->magic = ESPB_MGR_MANIFEST_MAGIC;
    copy->version = ESPB_MGR_MANIFEST_VERSION;
    copy->manifest_crc32 = calc_manifest_crc(copy);

    const EspbResult res = espb_blob_store_write_blob(
        &mgr->src_store,
        ESPB_MGR_MANIFEST_BLOB_ID,
        copy->version,
        0u,
        0u,
        0u,
        0u,
        copy,
        sizeof(*copy),
        0u,
        NULL);
    if (res == ESPB_OK) {
        mgr->manifest = *copy;
    }
    free(copy);
    return res;
}

static int32_t find_manifest_idx(const EspbMgrManifest *m, uint32_t module_id) {
    for (uint16_t i = 0; i < m->count; ++i) {
        if (m->entries[i].module_id == module_id) {
            return (int32_t)i;
        }
    }
    return -1;
}

static EspbMgrActiveSlot *find_active_slot(EspbManager *mgr, uint32_t module_id) {
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use && mgr->slots[i].module_id == module_id) {
            return &mgr->slots[i];
        }
    }
    return NULL;
}

static EspbMgrActiveSlot *alloc_active_slot(EspbManager *mgr) {
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (!mgr->slots[i].in_use) {
            memset(&mgr->slots[i], 0, sizeof(mgr->slots[i]));
            mgr->slots[i].src_map.page_map_slot = -1;
            mgr->slot_gen_seq = (mgr->slot_gen_seq + 1u) & 0x07FFFFFFu;
            if (mgr->slot_gen_seq == 0u) {
                mgr->slot_gen_seq = 1u;
            }
            mgr->slots[i].slot_gen = mgr->slot_gen_seq;
            return &mgr->slots[i];
        }
    }
    return NULL;
}

static EspbResult resolve_export_idx(const EspbModule *mod,
                                     const char *func_name,
                                     uint32_t *out_global_idx) {
    if (!mod || !func_name || !func_name[0] || !out_global_idx) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    for (uint32_t i = 0; i < mod->num_exports; ++i) {
        const EspbExportDesc *exp = &mod->exports[i];
        if (exp->kind == ESPB_IMPORT_KIND_FUNC &&
            exp->name && strcmp(exp->name, func_name) == 0) {
            if (exp->index >= mod->num_functions) {
                return ESPB_ERR_INVALID_FUNC_INDEX;
            }
            *out_global_idx = exp->index + mod->num_imported_funcs;
            return ESPB_OK;
        }
    }
    return ESPB_ERR_INVALID_FUNC_INDEX;
}

static EspbResult call_slot_export_locked(EspbMgrActiveSlot *slot,
                                          const char *func_name,
                                          const Value *args,
                                          uint32_t num_args,
                                          Value *results) {
    if (!slot || !slot->in_use || !func_name || !func_name[0]) {
        return ESPB_ERR_INVALID_OPERAND;
    }
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (slot->kind == ESPB_MGR_SLOT_AOT) {
        return espb_aot_runtime_module_call(&slot->aot_rt, func_name, args, num_args, results);
    }
#endif
    (void)num_args;
    if (!slot->instance || !slot->module) {
        return ESPB_ERR_INVALID_STATE;
    }
    uint32_t global_idx = 0u;
    EspbResult res = resolve_export_idx(slot->module, func_name, &global_idx);
    if (res != ESPB_OK) {
        return res;
    }

#if defined(CONFIG_ESPB_INTERPRETER_ENABLED) && CONFIG_ESPB_INTERPRETER_ENABLED
    if (slot->exec_policy == ESPB_MGR_EXEC_INTERP) {
        ExecutionContext *exec_ctx = init_execution_context();
        if (!exec_ctx) {
            return ESPB_ERR_MEMORY_ALLOC;
        }
        res = espb_call_function(slot->instance, exec_ctx, global_idx, args, results);
        free_execution_context(exec_ctx);
        return res;
    }
#endif

    EspbResult jit_res = ESPB_OK;
    if (espb_try_call_jit_compiled(slot->instance, global_idx, args, results, &jit_res)) {
        return jit_res;
    }

#if defined(CONFIG_ESPB_INTERPRETER_ENABLED) && CONFIG_ESPB_INTERPRETER_ENABLED
    ExecutionContext *exec_ctx = init_execution_context();
    if (!exec_ctx) {
        return ESPB_ERR_MEMORY_ALLOC;
    }
    res = espb_execute_function(slot->instance, exec_ctx, global_idx, args, results);
    free_execution_context(exec_ctx);
    return res;
#else
    return espb_execute_function_jit_only(slot->instance, NULL, global_idx, args, results);
#endif
}

uint32_t espb_contract_internal_refcount(const EspbContract *c);
void espb_contract_internal_free(EspbContract *c);
void espb_contract_internal_cleanup_consumer_locked(EspbManager *mgr, EspbMgrActiveSlot *consumer_slot);
static EspbResult run_module_locked(EspbManager *mgr,
                                    uint32_t module_id,
                                    const Value *args,
                                    uint32_t num_args,
                                    Value *out_result,
                                    uint32_t depth);
static EspbResult stop_module_tree_locked(EspbManager *mgr,
                                          uint32_t module_id,
                                          bool cascade,
                                          EspbMgrStopReason reason,
                                          uint32_t *out_stopped_ids,
                                          uint32_t max_stopped,
                                          uint32_t *io_stopped_count,
                                          uint32_t depth);
uint32_t espb_contract_internal_list_dependents_locked(EspbManager *mgr,
                                                      uint32_t provider_id,
                                                      uint32_t *out_ids,
                                                      uint32_t max_ids);
uint32_t espb_contract_internal_list_providers_locked(EspbManager *mgr,
                                                     uint32_t consumer_id,
                                                     uint32_t *out_ids,
                                                     uint32_t max_ids);

void espb_mgr_internal_lock(EspbManager *mgr) {
    mgr_lock(mgr);
}

void espb_mgr_internal_unlock(EspbManager *mgr) {
    mgr_unlock(mgr);
}

static inline int32_t make_worker_token(uint32_t slot_idx, uint32_t slot_gen) {
    return (int32_t)(((slot_gen & 0x07FFFFFFu) << 4) | (slot_idx & 0x0Fu));
}

static inline bool decode_worker_token(int32_t token, uint32_t *out_idx, uint32_t *out_gen) {
    if (token <= 0) {
        return false;
    }
    const uint32_t idx = (uint32_t)token & 0x0Fu;
    const uint32_t gen = ((uint32_t)token >> 4) & 0x07FFFFFFu;
    if (idx >= ESPB_MGR_MAX_ACTIVE_SLOTS || gen == 0u) {
        return false;
    }
    *out_idx = idx;
    *out_gen = gen;
    return true;
}

int32_t espb_mgr_internal_should_stop(const EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized || module_id == 0u) {
        return 1;
    }
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *s = &mgr->slots[i];
        if (__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE) && s->module_id == module_id) {
            return (__atomic_load_n(&s->stop_requested, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
        }
    }
    return 1;
}

uint32_t espb_mgr_internal_stop_reason(const EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized || module_id == 0u) {
        return (uint32_t)ESPB_MGR_STOP_REASON_NONE;
    }
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *s = &mgr->slots[i];
        if (__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE) && s->module_id == module_id) {
            return __atomic_load_n(&s->stop_reason, __ATOMIC_ACQUIRE);
        }
    }
    return (uint32_t)ESPB_MGR_STOP_REASON_NONE;
}

EspbMgrActiveSlot *espb_mgr_internal_find_slot(EspbManager *mgr, uint32_t module_id, uint8_t *out_idx);

int32_t espb_mgr_internal_worker_enter(EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized ||
        __atomic_load_n(&mgr->shutting_down, __ATOMIC_ACQUIRE) || module_id == 0u) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    if (__atomic_load_n(&mgr->shutting_down, __ATOMIC_ACQUIRE)) {
        mgr_unlock(mgr);
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    uint8_t idx = 0u;
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, &idx);
    if (!slot) {
        mgr_unlock(mgr);
        return (int32_t)ESPB_ERR_SECTION_NOT_FOUND;
    }
    if (__atomic_load_n(&slot->stop_requested, __ATOMIC_ACQUIRE) != 0u) {
        mgr_unlock(mgr);
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    const uint32_t gen = slot->slot_gen;
    __atomic_fetch_add(&slot->worker_count, 1u, __ATOMIC_ACQ_REL);
    mgr_unlock(mgr);
    return make_worker_token((uint32_t)idx, gen);
}

void espb_mgr_internal_worker_leave(EspbManager *mgr, int32_t worker_token) {
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!mgr || !decode_worker_token(worker_token, &idx, &gen)) {
        return;
    }
    EspbMgrActiveSlot *slot = &mgr->slots[idx];
    if (__atomic_load_n(&slot->slot_gen, __ATOMIC_ACQUIRE) != gen) {
        return;
    }
    uint32_t cur = __atomic_load_n(&slot->worker_count, __ATOMIC_ACQUIRE);
    while (cur > 0u) {
        if (__atomic_compare_exchange_n(&slot->worker_count, &cur, cur - 1u,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

int32_t espb_mgr_internal_worker_should_stop(const EspbManager *mgr, int32_t worker_token) {
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!mgr || !mgr->initialized || !decode_worker_token(worker_token, &idx, &gen)) {
        return 1;
    }
    const EspbMgrActiveSlot *slot = &mgr->slots[idx];
    if (!__atomic_load_n(&slot->in_use, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&slot->slot_gen, __ATOMIC_ACQUIRE) != gen) {
        return 1;
    }
    return (__atomic_load_n(&slot->stop_requested, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

uint32_t espb_mgr_internal_worker_stop_reason(const EspbManager *mgr, int32_t worker_token) {
    uint32_t idx = 0u;
    uint32_t gen = 0u;
    if (!mgr || !mgr->initialized || !decode_worker_token(worker_token, &idx, &gen)) {
        return (uint32_t)ESPB_MGR_STOP_REASON_NONE;
    }
    const EspbMgrActiveSlot *slot = &mgr->slots[idx];
    if (__atomic_load_n(&slot->slot_gen, __ATOMIC_ACQUIRE) == gen) {
        return __atomic_load_n(&slot->stop_reason, __ATOMIC_ACQUIRE);
    }
    return (uint32_t)ESPB_MGR_STOP_REASON_NONE;
}

EspbMgrActiveSlot *espb_mgr_internal_find_slot(EspbManager *mgr, uint32_t module_id, uint8_t *out_idx) {
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use && mgr->slots[i].module_id == module_id) {
            if (out_idx) {
                *out_idx = (uint8_t)i;
            }
            return &mgr->slots[i];
        }
    }
    return NULL;
}

EspbResult espb_mgr_internal_call_export_locked(EspbMgrActiveSlot *slot,
                                                const char *func_name,
                                                const Value *args,
                                                uint32_t num_args,
                                                Value *out_result) {
    return call_slot_export_locked(slot, func_name, args, num_args, out_result);
}

static void release_slot_locked(EspbManager *mgr, EspbMgrActiveSlot *slot) {
    if (!slot || !slot->in_use) {
        return;
    }
    espb_contract_internal_cleanup_consumer_locked(mgr, slot);
    if (slot->contract) {
        espb_contract_internal_free(slot->contract);
        slot->contract = NULL;
    }
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (slot->kind == ESPB_MGR_SLOT_AOT) {
        espb_aot_runtime_module_unload(&slot->aot_rt);
    }
#endif
    if (slot->instance) {
        espb_free_instance(slot->instance);
        slot->instance = NULL;
    }
    if (slot->module) {
        espb_free_module(slot->module);
        slot->module = NULL;
    }
    if (slot->src_map.is_mapped) {
        espb_blob_store_unmap(&mgr->src_store, &slot->src_map);
    }
    if (slot->ram_copy) {
        free(slot->ram_copy);
        slot->ram_copy = NULL;
        slot->ram_copy_size = 0u;
    }
    __atomic_store_n(&slot->in_use, false, __ATOMIC_RELEASE);
    memset(slot, 0, sizeof(*slot));
    slot->src_map.page_map_slot = -1;
}

static void signal_slot_stop_locked(EspbManager *mgr,
                                    EspbMgrActiveSlot *slot,
                                    EspbMgrStopReason reason) {
    if (!slot || !slot->in_use) {
        return;
    }
    /* First stop request owns the reason; publish it before the stop flag. */
    const uint32_t prev = __atomic_load_n(&slot->stop_requested, __ATOMIC_ACQUIRE);
    if (prev == 0u) {
        __atomic_store_n(&slot->stop_reason, (uint32_t)reason, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->stop_requested, 1u, __ATOMIC_RELEASE);
    }
    if (prev == 0u && slot->contract != NULL) {
        Value arg = ESPB_I32((int32_t)reason);
        (void)espb_mgr_contract_emit(mgr, slot->module_id, ESPB_CONTRACT_SLOT_STOP, &arg, 1u);
    }
}

static uint32_t effective_stop_timeout_ms(const EspbManager *mgr) {
    return (mgr && mgr->stop_timeout_ms > 0u)
        ? mgr->stop_timeout_ms : ESPB_MGR_DEFAULT_STOP_TIMEOUT_MS;
}

static bool any_slot_has_workers(const EspbManager *mgr, const uint32_t *gens) {
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (gens[i] != 0u &&
            __atomic_load_n(&mgr->slots[i].in_use, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&mgr->slots[i].slot_gen, __ATOMIC_ACQUIRE) == gens[i] &&
            __atomic_load_n(&mgr->slots[i].worker_count, __ATOMIC_ACQUIRE) > 0u) {
            return true;
        }
    }
    return false;
}

static void drain_workers_locked(EspbManager *mgr, const uint32_t *gens) {
    const uint32_t timeout_ms = effective_stop_timeout_ms(mgr);
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    const TickType_t start_ticks = xTaskGetTickCount();
    while (any_slot_has_workers(mgr, gens)) {
        if ((TickType_t)(xTaskGetTickCount() - start_ticks) >= timeout_ticks) {
            break;
        }
        mgr_unlock(mgr);
        vTaskDelay(pdMS_TO_TICKS(10u));
        mgr_lock(mgr);
    }
}

static EspbResult stop_slot_locked(EspbManager *mgr,
                                   EspbMgrActiveSlot *slot,
                                   EspbMgrStopReason reason) {
    if (!slot || !slot->in_use) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    const uint32_t target_id = slot->module_id;
    const uint32_t target_gen = slot->slot_gen;
    const uint32_t slot_idx = (uint32_t)(slot - mgr->slots);

    /* Phase 1: signal cooperative stop flag + optional ESPB_CONTRACT_SLOT_STOP callback. */
    signal_slot_stop_locked(mgr, slot, reason);

    /* Phase 2: drain live workers without holding mgr->lock so tasks can exit cleanly. */
    if (__atomic_load_n(&slot->worker_count, __ATOMIC_ACQUIRE) > 0u) {
        uint32_t gens[ESPB_MGR_MAX_ACTIVE_SLOTS];
        memset(gens, 0, sizeof(gens));
        gens[slot_idx] = target_gen;
        drain_workers_locked(mgr, gens);
    }

    /* Re-validate slot instance after possible unlock during drain. */
    slot = &mgr->slots[slot_idx];
    if (!slot->in_use || slot->slot_gen != target_gen || slot->module_id != target_id) {
        return ESPB_OK;
    }
    const uint32_t remaining = __atomic_load_n(&slot->worker_count, __ATOMIC_ACQUIRE);
    if (remaining > 0u) {
        ESP_LOGW(TAG, "Stop timeout for 0x%08lx (%u worker(s) still running); slot retained",
                 (unsigned long)target_id, (unsigned)remaining);
        return ESPB_ERR_INVALID_STATE;
    }

    /* Phase 3: final deinit and safe memory release. */
    if (slot->deinit_name[0] != '\0') {
        const EspbResult dr = call_slot_export_locked(slot, slot->deinit_name, NULL, 0u, NULL);
        if (dr != ESPB_OK && dr != ESPB_ERR_INVALID_FUNC_INDEX) {
            ESP_LOGW(TAG, "deinit '%s' for 0x%08lx returned %d",
                     slot->deinit_name, (unsigned long)slot->module_id, (int)dr);
        }
    }
    release_slot_locked(mgr, slot);
    return ESPB_OK;
}

static void mgr_worker_task(void *arg) {
    EspbManager *mgr = (EspbManager *)arg;
    EspbMgrCmd cmd;
    for (;;) {
        /* Idle worker sleeps indefinitely; queued commands are its only wake source. */
        if (xQueueReceive(mgr->cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (cmd.type == MGR_CMD_EXIT) {
            break;
        }
        switch (cmd.type) {
            case MGR_CMD_RUN_SEQUENCE: {
                uint32_t executed = 0u;
                (void)espb_mgr_run_sequence(mgr, &executed);
                break;
            }
            case MGR_CMD_RUN_MODULE:
                (void)espb_mgr_run_module(mgr, cmd.module_id, NULL, 0u, NULL);
                break;
            case MGR_CMD_STOP_ALL:
                (void)espb_mgr_stop_all(mgr);
                break;
            default:
                break;
        }
    }
    /* Signal completion; deinit owns the semaphore, queue and manager storage. */
    xSemaphoreGive(mgr->worker_done);
    vTaskDelete(NULL);
}

EspbMgrConfig espb_mgr_default_config(void) {
    EspbMgrConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.src_partition_label = ESPB_SRC_PARTITION_LABEL;
    cfg.aot_partition_label = NULL;
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    cfg.enable_aot_store = true;
#else
    cfg.enable_aot_store = false;
#endif
    cfg.auto_create_task = false;
    cfg.task_stack_bytes = 8192u;
    cfg.task_priority = tskIDLE_PRIORITY + 2;
    cfg.queue_depth = 8u;
    cfg.stop_timeout_ms = ESPB_MGR_DEFAULT_STOP_TIMEOUT_MS;
    return cfg;
}

EspbResult espb_mgr_init(EspbManager *mgr, const EspbMgrConfig *cfg) {
    if (!mgr) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (mgr->initialized) {
        espb_mgr_deinit(mgr);
        /* A timed-out deinit deliberately retains live workers and their code.
         * Never overwrite that manager state or its lock/store on re-init. */
        if (mgr->initialized) {
            return ESPB_ERR_INVALID_STATE;
        }
    }
    memset(mgr, 0, sizeof(*mgr));
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        mgr->slots[i].src_map.page_map_slot = -1;
    }

    const EspbMgrConfig c = cfg ? *cfg : espb_mgr_default_config();
    mgr->stop_timeout_ms = (c.stop_timeout_ms > 0u) ? c.stop_timeout_ms : ESPB_MGR_DEFAULT_STOP_TIMEOUT_MS;
    mgr->lock = xSemaphoreCreateRecursiveMutex();
    if (!mgr->lock) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    const EspbBlobStoreConfig src_cfg = {
        .partition_label = (c.src_partition_label && c.src_partition_label[0])
            ? c.src_partition_label : ESPB_SRC_PARTITION_LABEL,
        .partition_subtype = ESPB_SRC_PARTITION_SUBTYPE,
        .magic_sb = ESPB_SRC_MAGIC_SB,
        .format_version = ESPB_SRC_FMT_VER,
        .mmap_type = ESP_PARTITION_MMAP_DATA,
    };
    EspbResult res = espb_blob_store_init(&mgr->src_store, &src_cfg);
    if (res != ESPB_OK) {
        vSemaphoreDelete(mgr->lock);
        mgr->lock = NULL;
        return res;
    }

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (c.enable_aot_store) {
        if (espb_aot_store_get_info(NULL, NULL, NULL) == ESPB_OK) {
            mgr->aot_ready = espb_aot_got_is_initialized();
        } else if (espb_aot_got_is_initialized() &&
                   espb_aot_store_init(c.aot_partition_label) == ESPB_OK) {
            mgr->aot_ready = true;
        } else {
            ESP_LOGW(TAG, "AOT store/GOT unavailable; running in standard zero-copy mode");
            mgr->aot_ready = false;
        }
    }
#endif

    res = load_manifest_locked(mgr);
    if (res != ESPB_OK) {
        espb_blob_store_deinit(&mgr->src_store);
        vSemaphoreDelete(mgr->lock);
        mgr->lock = NULL;
        return res;
    }

    if (c.auto_create_task) {
        const uint32_t depth = (c.queue_depth > 0u) ? c.queue_depth : 8u;
        const uint32_t stack = (c.task_stack_bytes > 0u) ? c.task_stack_bytes : 8192u;
        const UBaseType_t prio = (c.task_priority > 0u) ? c.task_priority : (tskIDLE_PRIORITY + 2);
        mgr->cmd_queue = xQueueCreate(depth, sizeof(EspbMgrCmd));
        mgr->worker_done = xSemaphoreCreateBinary();
        if (!mgr->cmd_queue || !mgr->worker_done ||
            xTaskCreate(mgr_worker_task, "espb_mgr", stack, mgr, prio, &mgr->worker_task) != pdPASS) {
            if (mgr->worker_done) {
                vSemaphoreDelete(mgr->worker_done);
                mgr->worker_done = NULL;
            }
            if (mgr->cmd_queue) {
                vQueueDelete(mgr->cmd_queue);
                mgr->cmd_queue = NULL;
            }
            espb_blob_store_deinit(&mgr->src_store);
            vSemaphoreDelete(mgr->lock);
            mgr->lock = NULL;
            return ESPB_ERR_OUT_OF_MEMORY;
        }
    }

    mgr->initialized = true;
    return ESPB_OK;
}

void espb_mgr_deinit(EspbManager *mgr) {
    if (!mgr || !mgr->initialized) {
        return;
    }
    bool expected = false;
    if (!__atomic_compare_exchange_n(&mgr->deinit_in_progress, &expected, true,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return; /* Another caller owns teardown; never drain/release concurrently. */
    }
    /* Close admission, then synchronize with any API call already inside the manager. */
    __atomic_store_n(&mgr->shutting_down, true, __ATOMIC_RELEASE);
    if (mgr->lock) {
        mgr_lock(mgr);
        mgr_unlock(mgr);
    }
    while (__atomic_load_n(&mgr->queue_submitters, __ATOMIC_ACQUIRE) != 0u) {
        vTaskDelay(pdMS_TO_TICKS(1u));
    }
    if (mgr->worker_task) {
        EspbMgrCmd exit_cmd = { .type = MGR_CMD_EXIT, .module_id = 0u };
        /* Queue EXIT behind pending work; this also wakes an idle worker. */
        (void)xQueueSend(mgr->cmd_queue, &exit_cmd, portMAX_DELAY);
        /* Binary semaphore provides the cross-core completion barrier. */
        (void)xSemaphoreTake(mgr->worker_done, portMAX_DELAY);
        mgr->worker_task = NULL;
    }
    if (mgr->cmd_queue) {
        vQueueDelete(mgr->cmd_queue);
        mgr->cmd_queue = NULL;
    }
    if (mgr->worker_done) {
        vSemaphoreDelete(mgr->worker_done);
        mgr->worker_done = NULL;
    }
    if (mgr->lock) {
        mgr_lock(mgr);
    }
    {
        uint32_t gens[ESPB_MGR_MAX_ACTIVE_SLOTS];
        memset(gens, 0, sizeof(gens));
        for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
            if (mgr->slots[i].in_use) {
                signal_slot_stop_locked(mgr, &mgr->slots[i], ESPB_MGR_STOP_REASON_DEINIT);
                gens[i] = mgr->slots[i].slot_gen;
            }
        }
        drain_workers_locked(mgr, gens);
        bool workers_remaining = false;
        for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
            const uint32_t rem = __atomic_load_n(&mgr->slots[i].worker_count, __ATOMIC_ACQUIRE);
            if (mgr->slots[i].in_use && rem > 0u) {
                ESP_LOGE(TAG, "deinit timeout for 0x%08lx (%u worker(s) still running); manager retained",
                         (unsigned long)mgr->slots[i].module_id, (unsigned)rem);
                workers_remaining = true;
            }
        }
        if (workers_remaining) {
            /* Keep module code, mappings, store and lock alive for late worker exits. */
            mgr_unlock(mgr);
            __atomic_store_n(&mgr->deinit_in_progress, false, __ATOMIC_RELEASE);
            return;
        }
    }
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use && mgr->slots[i].deinit_name[0] != '\0') {
            const EspbResult dr = call_slot_export_locked(
                &mgr->slots[i], mgr->slots[i].deinit_name, NULL, 0u, NULL);
            if (dr != ESPB_OK && dr != ESPB_ERR_INVALID_FUNC_INDEX) {
                ESP_LOGW(TAG, "deinit '%s' for 0x%08lx returned %d",
                         mgr->slots[i].deinit_name,
                         (unsigned long)mgr->slots[i].module_id, (int)dr);
            }
            mgr->slots[i].deinit_name[0] = '\0';
        }
    }
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            espb_contract_internal_cleanup_consumer_locked(mgr, &mgr->slots[i]);
        }
    }
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            release_slot_locked(mgr, &mgr->slots[i]);
        }
    }
    espb_blob_store_deinit(&mgr->src_store);
    if (mgr->lock) {
        mgr_unlock(mgr);
        vSemaphoreDelete(mgr->lock);
        mgr->lock = NULL;
    }
    espb_contract_host_unbind_if_matches(mgr);
    memset(mgr, 0, sizeof(*mgr));
}

EspbResult espb_mgr_upload_begin(EspbManager *mgr,
                                 EspbMgrUpload *upload,
                                 uint32_t module_id,
                                 uint32_t module_version,
                                 size_t total_size,
                                 uint32_t flags) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || !upload) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (module_id == ESPB_MGR_MANIFEST_BLOB_ID || total_size < 4u) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(upload, 0, sizeof(*upload));
    mgr_lock(mgr);
    if (mgr_is_shutting_down(mgr)) {
        mgr_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }
    const EspbResult res = espb_blob_store_write_begin(
        &mgr->src_store, &upload->writer,
        module_id, module_version, 0u, 0u, 0u, flags, total_size);
    mgr_unlock(mgr);
    if (res == ESPB_OK) {
        upload->active = true;
    }
    return res;
}

EspbResult espb_mgr_upload_chunk(EspbManager *mgr,
                                 EspbMgrUpload *upload,
                                 const void *data,
                                 size_t len) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || !upload || !upload->active) {
        return ESPB_ERR_INVALID_STATE;
    }
    if (len == 0u) {
        return ESPB_OK;
    }
    if (!data) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    const uint8_t *bytes = (const uint8_t *)data;
    if (upload->header_prefix_len < 4u) {
        size_t need = 4u - upload->header_prefix_len;
        if (need > len) {
            need = len;
        }
        memcpy(upload->header_prefix + upload->header_prefix_len, bytes, need);
        upload->header_prefix_len += need;
        if (upload->header_prefix_len == 4u) {
            uint32_t magic = 0u;
            memcpy(&magic, upload->header_prefix, 4u);
            upload->is_valid_espb_magic = (magic == ESPB_MAGIC_NUMBER);
        }
    }
    mgr_lock(mgr);
    const EspbResult res = espb_blob_store_write_chunk(&upload->writer, data, len);
    mgr_unlock(mgr);
    if (res != ESPB_OK) {
        upload->active = false;
    }
    return res;
}

EspbResult espb_mgr_upload_commit(EspbManager *mgr,
                                  EspbMgrUpload *upload,
                                  uint32_t expected_crc32,
                                  uint32_t *out_crc32) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || !upload || !upload->active) {
        return ESPB_ERR_INVALID_STATE;
    }
    upload->active = false;
    if (upload->header_prefix_len < 4u || !upload->is_valid_espb_magic) {
        espb_blob_store_write_abort(&upload->writer);
        ESP_LOGE(TAG, "Rejecting upload for 0x%08lx: invalid ESPB magic",
                 (unsigned long)upload->writer.id);
        return ESPB_ERR_INVALID_MAGIC;
    }

    const uint32_t mod_id = upload->writer.id;
    const uint32_t mod_ver = upload->writer.version;
    const uint32_t crc = upload->writer.crc;

    mgr_lock(mgr);
    EspbResult res = espb_blob_store_write_commit(&upload->writer, expected_crc32, NULL);
    if (res == ESPB_OK) {
        const int32_t idx = find_manifest_idx(&mgr->manifest, mod_id);
        if (idx >= 0) {
            EspbMgrManifest *next = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
            if (next) {
                *next = mgr->manifest;
                next->entries[idx].module_version = mod_ver;
                next->entries[idx].source_crc32 = crc;
                next->entries[idx].boot_attempts = 0u;
                next->entries[idx].flags &= (uint8_t)~ESPB_MGR_FLAG_QUARANTINE;
                (void)save_manifest_locked(mgr, next);
                free(next);
            }
        }
        if (out_crc32) {
            *out_crc32 = crc;
        }
    }
    mgr_unlock(mgr);
    return res;
}

void espb_mgr_upload_abort(EspbManager *mgr, EspbMgrUpload *upload) {
    if (!upload) {
        return;
    }
    if (mgr && mgr->initialized && upload->active) {
        mgr_lock(mgr);
        espb_blob_store_write_abort(&upload->writer);
        mgr_unlock(mgr);
    }
    memset(upload, 0, sizeof(*upload));
}

EspbResult espb_mgr_put_module(EspbManager *mgr,
                               uint32_t module_id,
                               uint32_t module_version,
                               const void *data,
                               size_t size,
                               uint32_t expected_crc32,
                               uint32_t *out_crc32) {
    EspbMgrUpload up;
    EspbResult res = espb_mgr_upload_begin(mgr, &up, module_id, module_version, size, 0u);
    if (res != ESPB_OK) {
        return res;
    }
    res = espb_mgr_upload_chunk(mgr, &up, data, size);
    if (res != ESPB_OK) {
        espb_mgr_upload_abort(mgr, &up);
        return res;
    }
    return espb_mgr_upload_commit(mgr, &up, expected_crc32, out_crc32);
}

EspbResult espb_mgr_get_manifest(EspbManager *mgr, EspbMgrManifest *out_manifest) {
    if (!mgr || !mgr->initialized || !out_manifest) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    mgr_lock(mgr);
    *out_manifest = mgr->manifest;
    mgr_unlock(mgr);
    return ESPB_OK;
}

EspbResult espb_mgr_set_manifest(EspbManager *mgr, const EspbMgrManifest *manifest) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || !manifest) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    mgr_lock(mgr);
    const EspbResult res = save_manifest_locked(mgr, manifest);
    mgr_unlock(mgr);
    return res;
}

EspbResult espb_mgr_upsert_entry(EspbManager *mgr, const EspbMgrManifestEntry *entry) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || !entry || entry->module_id == ESPB_MGR_MANIFEST_BLOB_ID) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    mgr_lock(mgr);
    EspbMgrManifest *next = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
    if (!next) {
        mgr_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    *next = mgr->manifest;
    int32_t idx = find_manifest_idx(next, entry->module_id);
    if (idx < 0) {
        if (next->count >= ESPB_MGR_MAX_MANIFEST_ENTRIES) {
            free(next);
            mgr_unlock(mgr);
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        idx = (int32_t)next->count++;
    }
    next->entries[idx] = *entry;
    if (next->entries[idx].source_crc32 == 0u) {
        EspbBlobCatalogEntry blob;
        if (espb_blob_store_find(&mgr->src_store, entry->module_id, &blob) == ESPB_OK) {
            next->entries[idx].source_crc32 = blob.mod_crc32;
            if (next->entries[idx].module_version == 0u) {
                next->entries[idx].module_version = blob.version;
            }
        }
    }
    const EspbResult res = save_manifest_locked(mgr, next);
    free(next);
    mgr_unlock(mgr);
    return res;
}

EspbResult espb_mgr_remove_module_ex(EspbManager *mgr,
                                     uint32_t module_id,
                                     bool remove_aot_cache,
                                     uint32_t trans_flags) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    if (find_active_slot(mgr, module_id) != NULL) {
        const bool cascade = (trans_flags & ESPB_MGR_TRANS_CASCADE) != 0u;
        const bool rollback = (trans_flags & ESPB_MGR_TRANS_ROLLBACK) != 0u;
        uint32_t stopped_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
        uint32_t stopped_n = 0u;
        const EspbResult sr = stop_module_tree_locked(
            mgr, module_id, cascade, ESPB_MGR_STOP_REASON_REMOVE,
            rollback ? stopped_ids : NULL,
            rollback ? ESPB_MGR_MAX_ACTIVE_SLOTS : 0u,
            rollback ? &stopped_n : NULL, 0u);
        if (sr != ESPB_OK) {
            if (rollback && stopped_n > 0u) {
                for (int32_t ri = (int32_t)stopped_n - 1; ri >= 0; --ri) {
                    if (find_manifest_idx(&mgr->manifest, stopped_ids[ri]) >= 0) {
                        const EspbResult rb = run_module_locked(
                            mgr, stopped_ids[ri], NULL, 0u, NULL, 0u);
                        if (rb != ESPB_OK) {
                            ESP_LOGE(TAG, "remove rollback failed for 0x%08lx: %d",
                                     (unsigned long)stopped_ids[ri], (int)rb);
                        }
                    } else {
                        ESP_LOGW(TAG, "remove rollback cannot restart RAM module 0x%08lx",
                                 (unsigned long)stopped_ids[ri]);
                    }
                }
            }
            mgr_unlock(mgr);
            return sr;
        }
    }

    EspbResult res = espb_blob_store_remove(&mgr->src_store, module_id);
    const int32_t idx = find_manifest_idx(&mgr->manifest, module_id);
    if (idx >= 0) {
        EspbMgrManifest *next = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
        if (next) {
            *next = mgr->manifest;
            uint16_t out = 0u;
            for (uint16_t i = 0; i < next->count; ++i) {
                if ((int32_t)i == idx) {
                    continue;
                }
                next->entries[out++] = next->entries[i];
            }
            next->count = out;
            (void)save_manifest_locked(mgr, next);
            free(next);
        }
    }
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (remove_aot_cache && mgr->aot_ready) {
        (void)espb_aot_store_remove_module(module_id);
    }
#else
    (void)remove_aot_cache;
#endif
    mgr_unlock(mgr);
    return res;
}

EspbResult espb_mgr_remove_module(EspbManager *mgr, uint32_t module_id, bool remove_aot_cache) {
    return espb_mgr_remove_module_ex(mgr, module_id, remove_aot_cache, 0u);
}

static bool exec_mode_supported_locked(const EspbManager *mgr, uint8_t exec_policy) {
    if (!mgr) {
        return false;
    }
    switch (exec_policy) {
        case ESPB_MGR_EXEC_AUTO:
#if (defined(CONFIG_ESPB_INTERPRETER_ENABLED) && CONFIG_ESPB_INTERPRETER_ENABLED) ||     (defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED) ||     (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)
            return true;
#else
            return false;
#endif
        case ESPB_MGR_EXEC_INTERP:
#if defined(CONFIG_ESPB_INTERPRETER_ENABLED) && CONFIG_ESPB_INTERPRETER_ENABLED
            return true;
#else
            return false;
#endif
        case ESPB_MGR_EXEC_JIT:
#if defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED
            return true;
#else
            return false;
#endif
        case ESPB_MGR_EXEC_AOT_XIP_ONLY:
        case ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE:
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
            return mgr->aot_ready;
#else
            return false;
#endif
        default:
            return false;
    }
}

bool espb_mgr_exec_mode_supported(EspbManager *mgr, uint8_t exec_policy) {
    if (!mgr || !mgr->initialized) {
        return false;
    }
    mgr_lock(mgr);
    const bool ok = exec_mode_supported_locked(mgr, exec_policy);
    mgr_unlock(mgr);
    return ok;
}

EspbResult espb_mgr_get_capabilities(EspbManager *mgr, EspbMgrCapabilities *out_caps) {
    if (!mgr || !mgr->initialized || !out_caps) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_caps, 0, sizeof(*out_caps));
    mgr_lock(mgr);

#if defined(CONFIG_ESPB_INTERPRETER_ENABLED) && CONFIG_ESPB_INTERPRETER_ENABLED
    out_caps->exec_caps |= ESPB_MGR_CAP_EXEC_INTERP;
#endif
#if defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED
    out_caps->exec_caps |= ESPB_MGR_CAP_EXEC_JIT;
#endif
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (mgr->aot_ready) {
        out_caps->exec_caps |= ESPB_MGR_CAP_EXEC_AOT_XIP | ESPB_MGR_CAP_EXEC_AOT_COMPILE;
        out_caps->src_caps |= ESPB_MGR_CAP_SRC_AOT_FROM_RAM;
        out_caps->aot_layout_hash = espb_aot_instance_layout_hash();
        (void)espb_aot_store_get_space_info(&out_caps->aot_space);
    }
#endif
    out_caps->src_caps |= ESPB_MGR_CAP_SRC_FLASH_MMAP |
                          ESPB_MGR_CAP_SRC_FLASH_RAM |
                          ESPB_MGR_CAP_SRC_RAM_EPHEM;
    out_caps->feat_caps |= ESPB_MGR_CAP_FEAT_CONTRACTS |
                           ESPB_MGR_CAP_FEAT_CONTRACT_HOST |
                           ESPB_MGR_CAP_FEAT_QUARANTINE;
    if (mgr->cmd_queue) {
        out_caps->feat_caps |= ESPB_MGR_CAP_FEAT_ASYNC_QUEUE;
    }
#if defined(CONFIG_ESPB_MGR_ENABLE_CTL) && CONFIG_ESPB_MGR_ENABLE_CTL
    out_caps->feat_caps |= ESPB_MGR_CAP_FEAT_CTL_PROTOCOL;
#endif

    out_caps->max_manifest_entries = ESPB_MGR_MAX_MANIFEST_ENTRIES;
    out_caps->max_active_slots = ESPB_MGR_MAX_ACTIVE_SLOTS;
    out_caps->max_deps = ESPB_MGR_MAX_DEPS;
#if defined(CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE)
    out_caps->max_chunk_size = (uint32_t)(CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE > 64u
        ? CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE - 32u : 32u);
#else
    out_caps->max_chunk_size = 512u;
#endif
#if defined(CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE)
    out_caps->max_ram_module_size = (uint32_t)CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE;
#else
    out_caps->max_ram_module_size = 0u;
#endif
    out_caps->free_heap_bytes = esp_get_free_heap_size();
    (void)espb_blob_store_get_space_info(&mgr->src_store, &out_caps->src_space);

    uint32_t active = 0u;
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            active++;
        }
    }
    out_caps->active_count = active;
    mgr_unlock(mgr);
    return ESPB_OK;
}

static int32_t find_status_idx(const EspbMgrModuleStatus *items, uint32_t count, uint32_t module_id) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (items[i].module_id == module_id) {
            return (int32_t)i;
        }
    }
    return -1;
}

EspbResult espb_mgr_list_modules(EspbManager *mgr,
                                 EspbMgrModuleStatus *out_items,
                                 uint32_t max_items,
                                 uint32_t *out_count) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);

    enum { kMaxMerged = ESPB_BLOB_MAX_ENTRIES + ESPB_MGR_MAX_MANIFEST_ENTRIES + ESPB_MGR_MAX_ACTIVE_SLOTS };
    EspbMgrModuleStatus *tmp = (EspbMgrModuleStatus *)calloc(kMaxMerged, sizeof(EspbMgrModuleStatus));
    if (!tmp) {
        mgr_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    uint32_t n = 0u;

    /* 1. Manifest entries */
    for (uint16_t i = 0u; i < mgr->manifest.count && n < kMaxMerged; ++i) {
        const EspbMgrManifestEntry *me = &mgr->manifest.entries[i];
        if (me->module_id == ESPB_MGR_MANIFEST_BLOB_ID) {
            continue;
        }
        EspbMgrModuleStatus *st = &tmp[n++];
        st->module_id = me->module_id;
        st->module_version = me->module_version;
        st->source_crc32 = me->source_crc32;
        st->order = me->order;
        st->role = me->role;
        st->exec_policy = me->exec_policy;
        st->source_mode = me->source_mode;
        st->flags = me->flags;
        st->boot_attempts = me->boot_attempts;
        st->max_boot_attempts = me->max_boot_attempts;
        st->presence_flags |= ESPB_MGR_MOD_IN_MANIFEST;
        memcpy(st->depends_on, me->depends_on, sizeof(st->depends_on));
        memcpy(st->entry_name, me->entry_name, sizeof(st->entry_name));
        memcpy(st->deinit_name, me->deinit_name, sizeof(st->deinit_name));
    }

    /* 2. Flash source blobs (espb_src) */
    EspbBlobCatalogEntry *cat = (EspbBlobCatalogEntry *)malloc(sizeof(EspbBlobCatalogEntry) * ESPB_BLOB_MAX_ENTRIES);
    if (cat) {
        uint32_t cat_n = 0u;
        if (espb_blob_store_list(&mgr->src_store, cat, ESPB_BLOB_MAX_ENTRIES, &cat_n) == ESPB_OK) {
            for (uint32_t i = 0u; i < cat_n; ++i) {
                if (cat[i].id == ESPB_MGR_MANIFEST_BLOB_ID) {
                    continue;
                }
                int32_t idx = find_status_idx(tmp, n, cat[i].id);
                if (idx < 0) {
                    if (n >= kMaxMerged) continue;
                    idx = (int32_t)n++;
                    tmp[idx].module_id = cat[i].id;
                    tmp[idx].module_version = cat[i].version;
                }
                tmp[idx].source_size = cat[i].total_size;
                tmp[idx].source_crc32 = cat[i].mod_crc32;
                tmp[idx].presence_flags |= ESPB_MGR_MOD_IN_SRC_STORE;
            }
        }
        free(cat);
    }

    /* 3. Active runtime slots (including ephemeral RAM-only modules) */
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *s = &mgr->slots[i];
        if (!s->in_use) {
            continue;
        }
        int32_t idx = find_status_idx(tmp, n, s->module_id);
        if (idx < 0) {
            if (n >= kMaxMerged) continue;
            idx = (int32_t)n++;
            tmp[idx].module_id = s->module_id;
            tmp[idx].module_version = s->module_version;
            tmp[idx].source_crc32 = s->source_crc32;
            tmp[idx].role = s->role;
            tmp[idx].exec_policy = s->exec_policy;
            tmp[idx].source_mode = s->source_mode;
            memcpy(tmp[idx].depends_on, s->depends_on, sizeof(tmp[idx].depends_on));
            memcpy(tmp[idx].deinit_name, s->deinit_name, sizeof(tmp[idx].deinit_name));
        }
        tmp[idx].presence_flags |= ESPB_MGR_MOD_IS_ACTIVE;
        if (s->is_ephemeral_ram) {
            tmp[idx].presence_flags |= ESPB_MGR_MOD_IS_EPHEMERAL;
            if (tmp[idx].source_size == 0u) {
                tmp[idx].source_size = (uint32_t)s->ram_copy_size;
            }
        }
        tmp[idx].active_kind = (uint8_t)s->kind;
        tmp[idx].active_refcount = espb_contract_internal_refcount(s->contract);
    }

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (mgr->aot_ready) {
        for (uint32_t i = 0u; i < n; ++i) {
            EspbAotCatalogEntry ae;
            if (espb_aot_store_find(tmp[i].module_id, &ae) == ESPB_OK) {
                tmp[i].presence_flags |= ESPB_MGR_MOD_HAS_AOT_CACHE;
            }
        }
    }
#endif

    if (out_count) {
        *out_count = n;
    }
    if (out_items && max_items > 0u) {
        const uint32_t copy_n = (n < max_items) ? n : max_items;
        memcpy(out_items, tmp, copy_n * sizeof(EspbMgrModuleStatus));
    }
    free(tmp);
    mgr_unlock(mgr);
    return ESPB_OK;
}

EspbResult espb_mgr_set_module_flags(EspbManager *mgr,
                                     uint32_t module_id,
                                     uint8_t set_mask,
                                     uint8_t clear_mask) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || module_id == ESPB_MGR_MANIFEST_BLOB_ID) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    mgr_lock(mgr);
    const int32_t idx = find_manifest_idx(&mgr->manifest, module_id);
    if (idx < 0) {
        mgr_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbMgrManifest *next = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
    if (!next) {
        mgr_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    *next = mgr->manifest;
    uint8_t flags = next->entries[idx].flags;
    flags = (uint8_t)((flags & (uint8_t)~clear_mask) | set_mask);
    next->entries[idx].flags = flags;
    if ((clear_mask & ESPB_MGR_FLAG_QUARANTINE) != 0u) {
        next->entries[idx].boot_attempts = 0u;
    }
    const EspbResult res = save_manifest_locked(mgr, next);
    free(next);
    mgr_unlock(mgr);
    return res;
}

static void collect_dependents_locked(EspbManager *mgr,
                                      uint32_t provider_id,
                                      uint32_t *out_ids,
                                      uint32_t *io_count,
                                      uint32_t max_ids) {
    if (!mgr || !out_ids || !io_count || max_ids == 0u) {
        return;
    }
    uint32_t contract_deps[ESPB_MGR_MAX_ACTIVE_SLOTS];
    const uint32_t c_n = espb_contract_internal_list_dependents_locked(
        mgr, provider_id, contract_deps, ESPB_MGR_MAX_ACTIVE_SLOTS);
    for (uint32_t i = 0u; i < c_n; ++i) {
        bool dup = false;
        for (uint32_t j = 0u; j < *io_count; ++j) {
            if (out_ids[j] == contract_deps[i]) { dup = true; break; }
        }
        if (!dup && *io_count < max_ids) {
            out_ids[(*io_count)++] = contract_deps[i];
        }
    }
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *s = &mgr->slots[i];
        if (!s->in_use || s->module_id == provider_id) {
            continue;
        }
        for (uint32_t d = 0u; d < ESPB_MGR_MAX_DEPS; ++d) {
            if (s->depends_on[d] == provider_id) {
                bool dup = false;
                for (uint32_t j = 0u; j < *io_count; ++j) {
                    if (out_ids[j] == s->module_id) { dup = true; break; }
                }
                if (!dup && *io_count < max_ids) {
                    out_ids[(*io_count)++] = s->module_id;
                }
                break;
            }
        }
    }
}

static EspbResult stop_module_tree_locked(EspbManager *mgr,
                                          uint32_t module_id,
                                          bool cascade,
                                          EspbMgrStopReason reason,
                                          uint32_t *out_stopped_ids,
                                          uint32_t max_stopped,
                                          uint32_t *io_stopped_count,
                                          uint32_t depth) {
    if (depth > ESPB_MGR_MAX_ACTIVE_SLOTS) {
        return ESPB_ERR_INVALID_STATE;
    }
    EspbMgrActiveSlot *slot = find_active_slot(mgr, module_id);
    if (!slot) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    if (espb_contract_internal_refcount(slot->contract) > 0u) {
        if (!cascade) {
            return ESPB_ERR_INVALID_STATE;
        }
        uint32_t deps[ESPB_MGR_MAX_ACTIVE_SLOTS];
        uint32_t dep_n = 0u;
        collect_dependents_locked(mgr, module_id, deps, &dep_n, ESPB_MGR_MAX_ACTIVE_SLOTS);
        for (uint32_t i = 0u; i < dep_n; ++i) {
            if (find_active_slot(mgr, deps[i]) != NULL) {
                const EspbResult dr = stop_module_tree_locked(
                    mgr, deps[i], true, reason, out_stopped_ids, max_stopped, io_stopped_count, depth + 1u);
                if (dr != ESPB_OK && dr != ESPB_ERR_SECTION_NOT_FOUND) {
                    return dr;
                }
            }
        }
        slot = find_active_slot(mgr, module_id);
        if (!slot) {
            return ESPB_OK;
        }
        if (espb_contract_internal_refcount(slot->contract) > 0u) {
            /* External/host reference still held (cannot be cascaded away). */
            return ESPB_ERR_INVALID_STATE;
        }
    } else if (cascade) {
        uint32_t deps[ESPB_MGR_MAX_ACTIVE_SLOTS];
        uint32_t dep_n = 0u;
        collect_dependents_locked(mgr, module_id, deps, &dep_n, ESPB_MGR_MAX_ACTIVE_SLOTS);
        for (uint32_t i = 0u; i < dep_n; ++i) {
            if (find_active_slot(mgr, deps[i]) != NULL) {
                const EspbResult dr = stop_module_tree_locked(
                    mgr, deps[i], true, reason, out_stopped_ids, max_stopped, io_stopped_count, depth + 1u);
                if (dr != ESPB_OK && dr != ESPB_ERR_SECTION_NOT_FOUND) {
                    /* Never stop provider while any dependent failed to stop. */
                    return dr;
                }
            }
        }
        slot = find_active_slot(mgr, module_id);
        if (!slot) {
            return ESPB_OK;
        }
    }

    const EspbResult sr = stop_slot_locked(mgr, slot, reason);
    if (sr == ESPB_OK && out_stopped_ids && io_stopped_count && *io_stopped_count < max_stopped) {
        out_stopped_ids[(*io_stopped_count)++] = module_id;
    }
    return sr;
}

static EspbResult load_slot_locked(EspbManager *mgr,
                                   const EspbMgrManifestEntry *me,
                                   EspbMgrActiveSlot **out_slot) {
    EspbMgrActiveSlot *existing = find_active_slot(mgr, me->module_id);
    if (existing) {
        *out_slot = existing;
        return ESPB_OK;
    }

    if (!exec_mode_supported_locked(mgr, me->exec_policy)) {
        return ESPB_ERR_UNSUPPORTED;
    }

    EspbMgrActiveSlot *slot = alloc_active_slot(mgr);
    if (!slot) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    slot->module_id = me->module_id;
    slot->module_version = me->module_version;
    slot->source_crc32 = me->source_crc32;
    slot->role = me->role;
    slot->exec_policy = me->exec_policy;
    slot->source_mode = me->source_mode;
    slot->is_ephemeral_ram = 0u;
    memcpy(slot->depends_on, me->depends_on, sizeof(slot->depends_on));
    memcpy(slot->deinit_name, me->deinit_name, sizeof(slot->deinit_name));
    slot->deinit_name[sizeof(slot->deinit_name) - 1u] = '\0';

    EspbBlobCatalogEntry blob_entry;
    EspbResult res = espb_blob_store_find(&mgr->src_store, me->module_id, &blob_entry);
    if (res != ESPB_OK) {
        memset(slot, 0, sizeof(*slot));
        slot->src_map.page_map_slot = -1;
        return res;
    }
    slot->source_crc32 = blob_entry.mod_crc32;
    if (slot->module_version == 0u) {
        slot->module_version = blob_entry.version;
    }

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    const bool want_aot = mgr->aot_ready &&
        (me->exec_policy == ESPB_MGR_EXEC_AUTO ||
         me->exec_policy == ESPB_MGR_EXEC_AOT_XIP_ONLY ||
         me->exec_policy == ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE);
    if (want_aot) {
        EspbAotModuleSource src;
        if (me->source_mode == ESPB_MGR_SRC_RAM_COPY) {
            slot->ram_copy = (uint8_t *)malloc(blob_entry.total_size);
            if (!slot->ram_copy) {
                memset(slot, 0, sizeof(*slot));
                slot->src_map.page_map_slot = -1;
                return ESPB_ERR_OUT_OF_MEMORY;
            }
            res = espb_blob_store_read(&mgr->src_store, blob_entry.data_offset,
                                       slot->ram_copy, blob_entry.total_size);
            if (res != ESPB_OK) {
                free(slot->ram_copy);
                memset(slot, 0, sizeof(*slot));
                slot->src_map.page_map_slot = -1;
                return res;
            }
            slot->ram_copy_size = blob_entry.total_size;
            espb_aot_source_init_memory(&src, &slot->aot_mem_ctx,
                                        me->module_id, slot->module_version,
                                        slot->ram_copy, slot->ram_copy_size,
                                        blob_entry.mod_crc32);
        } else {
            espb_aot_source_init_blob_store(&src, &slot->aot_blob_ctx,
                                            &mgr->src_store,
                                            me->module_id, slot->module_version);
        }
        EspbAotLoadOptions opts = espb_aot_default_load_options();
        if (me->exec_policy == ESPB_MGR_EXEC_AOT_XIP_ONLY) {
            opts.policy = ESPB_AOT_POLICY_XIP_ONLY;
        } else if (me->exec_policy == ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE) {
            opts.policy = ESPB_AOT_POLICY_FORCE_RECOMPILE;
        } else {
            opts.policy = ESPB_AOT_POLICY_AUTO;
        }
        /* Explicit AOT policies must never silently pass by running JIT/interpreter. */
        if (me->exec_policy == ESPB_MGR_EXEC_AOT_XIP_ONLY ||
            me->exec_policy == ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE) {
            opts.allow_jit_fallback = false;
            opts.allow_interp_fallback = false;
        }
        res = espb_aot_load_or_compile(&src, &opts, &slot->aot_rt);
        if (res != ESPB_OK) {
            if (slot->ram_copy) {
                free(slot->ram_copy);
            }
            memset(slot, 0, sizeof(*slot));
            slot->src_map.page_map_slot = -1;
            return res;
        }
        slot->kind = ESPB_MGR_SLOT_AOT;
        slot->in_use = true;
        *out_slot = slot;
        return ESPB_OK;
    }
#endif

    /* Standard zero-copy MMAP_DATA (or explicit RAM_COPY) execution path. */
    const uint8_t *src_data = NULL;
    size_t src_size = 0u;
    if (me->source_mode == ESPB_MGR_SRC_RAM_COPY) {
        slot->ram_copy = (uint8_t *)malloc(blob_entry.total_size);
        if (!slot->ram_copy) {
            memset(slot, 0, sizeof(*slot));
            slot->src_map.page_map_slot = -1;
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        res = espb_blob_store_read(&mgr->src_store, blob_entry.data_offset,
                                   slot->ram_copy, blob_entry.total_size);
        if (res != ESPB_OK) {
            free(slot->ram_copy);
            memset(slot, 0, sizeof(*slot));
            slot->src_map.page_map_slot = -1;
            return res;
        }
        slot->ram_copy_size = blob_entry.total_size;
        src_data = slot->ram_copy;
        src_size = slot->ram_copy_size;
    } else {
        res = espb_blob_store_map_entry(&mgr->src_store, &blob_entry, &slot->src_map);
        if (res != ESPB_OK || !slot->src_map.is_mapped || !slot->src_map.mapped_base) {
            memset(slot, 0, sizeof(*slot));
            slot->src_map.page_map_slot = -1;
            return (res != ESPB_OK) ? res : ESPB_ERR_MEMORY_ALLOC;
        }
        src_data = slot->src_map.mapped_base;
        src_size = slot->src_map.mapped_size;
    }

    res = espb_parse_module(&slot->module, src_data, src_size);
    if (res != ESPB_OK || !slot->module) {
        slot->in_use = true;
        release_slot_locked(mgr, slot);
        return (res != ESPB_OK) ? res : ESPB_ERR_PARSE_ERROR;
    }

#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (me->exec_policy == ESPB_MGR_EXEC_INTERP) {
        espb_aot_set_jit_precompile_suppressed(true);
    }
#endif
    res = espb_instantiate(&slot->instance, slot->module);
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    if (me->exec_policy == ESPB_MGR_EXEC_INTERP) {
        espb_aot_set_jit_precompile_suppressed(false);
    }
#endif
    if (res != ESPB_OK || !slot->instance) {
        slot->in_use = true;
        release_slot_locked(mgr, slot);
        return (res != ESPB_OK) ? res : ESPB_ERR_RUNTIME_ERROR;
    }

#if defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED
    if (me->exec_policy == ESPB_MGR_EXEC_JIT && slot->instance->jit_hot_function_count == 0u) {
        (void)espb_jit_precompile_selected_functions(slot->instance, NULL);
    }
#endif

    slot->kind = ESPB_MGR_SLOT_STANDARD;
    slot->in_use = true;
    *out_slot = slot;
    return ESPB_OK;
}

static EspbResult run_module_locked(EspbManager *mgr,
                                    uint32_t module_id,
                                    const Value *args,
                                    uint32_t num_args,
                                    Value *out_result,
                                    uint32_t depth) {
    if (__atomic_load_n(&mgr->shutting_down, __ATOMIC_ACQUIRE) ||
        depth > ESPB_MGR_MAX_ACTIVE_SLOTS) {
        return ESPB_ERR_INVALID_STATE;
    }
    const int32_t idx = find_manifest_idx(&mgr->manifest, module_id);
    if (idx < 0) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbMgrManifestEntry me = mgr->manifest.entries[idx];
    if ((me.flags & ESPB_MGR_FLAG_QUARANTINE) != 0u) {
        return ESPB_ERR_INVALID_STATE;
    }

    /* Boot-loop quarantine guard: increment before entering module code. */
    const bool track_attempts = (me.max_boot_attempts > 0u);
    if (track_attempts) {
        if (me.boot_attempts >= me.max_boot_attempts) {
            me.flags |= ESPB_MGR_FLAG_QUARANTINE;
            (void)espb_mgr_upsert_entry(mgr, &me);
            return ESPB_ERR_INVALID_STATE;
        }
        me.boot_attempts++;
        (void)espb_mgr_upsert_entry(mgr, &me);
    }

    /* Ensure declared dependencies are started first. */
    for (uint32_t i = 0; i < ESPB_MGR_MAX_DEPS; ++i) {
        const uint32_t dep_id = me.depends_on[i];
        if (dep_id == 0u || dep_id == module_id) {
            continue;
        }
        if (!find_active_slot(mgr, dep_id)) {
            const EspbResult dr = run_module_locked(mgr, dep_id, NULL, 0u, NULL, depth + 1u);
            if (dr != ESPB_OK) {
                return dr;
            }
        }
    }

    const bool already_loaded = (find_active_slot(mgr, module_id) != NULL);
    EspbMgrActiveSlot *slot = NULL;
    EspbResult res = load_slot_locked(mgr, &me, &slot);
    if (res != ESPB_OK) {
        return res;
    }

    if (me.entry_name[0] != '\0' && !(already_loaded && me.role == ESPB_MGR_ROLE_RESIDENT)) {
        res = call_slot_export_locked(slot, me.entry_name, args, num_args, out_result);
    }

    if (me.role == ESPB_MGR_ROLE_ONESHOT) {
        release_slot_locked(mgr, slot);
    } else if (res != ESPB_OK && !already_loaded) {
        release_slot_locked(mgr, slot);
    }

    if (track_attempts && res == ESPB_OK) {
        me.boot_attempts = 0u;
        (void)espb_mgr_upsert_entry(mgr, &me);
    }
    return res;
}

EspbResult espb_mgr_run_memory(EspbManager *mgr,
                               const EspbMgrMemorySpec *spec,
                               const Value *args,
                               uint32_t num_args,
                               Value *out_result) {
    if (!mgr || !mgr->initialized || !spec || !spec->data || spec->size < 4u ||
        spec->module_id == 0u || spec->module_id == ESPB_MGR_MANIFEST_BLOB_ID) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    uint32_t magic = 0u;
    memcpy(&magic, spec->data, 4u);
    if (magic != ESPB_MAGIC_NUMBER) {
        return ESPB_ERR_INVALID_MAGIC;
    }
    const uint32_t crc = espb_blob_calc_bytes_crc32(spec->data, spec->size);
    if (spec->expected_crc32 != 0u && crc != spec->expected_crc32) {
        return ESPB_ERR_VALIDATION_FAILED;
    }

    mgr_lock(mgr);
    if (__atomic_load_n(&mgr->shutting_down, __ATOMIC_ACQUIRE)) {
        mgr_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }
    if (!exec_mode_supported_locked(mgr, spec->exec_policy)) {
        mgr_unlock(mgr);
        return ESPB_ERR_UNSUPPORTED;
    }
    if (find_active_slot(mgr, spec->module_id) != NULL) {
        mgr_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }

    /* Ensure declared dependencies (Flash/AOT/RAM resident modules) are active first. */
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_DEPS; ++i) {
        const uint32_t dep_id = spec->depends_on[i];
        if (dep_id == 0u || dep_id == spec->module_id) {
            continue;
        }
        if (!find_active_slot(mgr, dep_id)) {
            const EspbResult dr = run_module_locked(mgr, dep_id, NULL, 0u, NULL, 1u);
            if (dr != ESPB_OK) {
                mgr_unlock(mgr);
                return dr;
            }
        }
    }

    EspbMgrActiveSlot *slot = alloc_active_slot(mgr);
    if (!slot) {
        mgr_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    slot->ram_copy = (uint8_t *)malloc(spec->size);
    if (!slot->ram_copy) {
        memset(slot, 0, sizeof(*slot));
        slot->src_map.page_map_slot = -1;
        mgr_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memcpy(slot->ram_copy, spec->data, spec->size);
    slot->ram_copy_size = spec->size;
    slot->module_id = spec->module_id;
    slot->module_version = spec->module_version;
    slot->source_crc32 = crc;
    slot->role = spec->role;
    slot->exec_policy = spec->exec_policy;
    slot->source_mode = ESPB_MGR_SRC_RAM_COPY;
    slot->is_ephemeral_ram = 1u;
    memcpy(slot->depends_on, spec->depends_on, sizeof(slot->depends_on));
    if (spec->deinit_name) {
        strncpy(slot->deinit_name, spec->deinit_name, sizeof(slot->deinit_name) - 1u);
        slot->deinit_name[sizeof(slot->deinit_name) - 1u] = '\0';
    }

    EspbResult res = ESPB_OK;
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
    const bool want_aot = mgr->aot_ready &&
        (spec->exec_policy == ESPB_MGR_EXEC_AUTO ||
         spec->exec_policy == ESPB_MGR_EXEC_AOT_XIP_ONLY ||
         spec->exec_policy == ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE);
    if (want_aot) {
        EspbAotModuleSource src;
        espb_aot_source_init_memory(&src, &slot->aot_mem_ctx,
                                    spec->module_id, spec->module_version,
                                    slot->ram_copy, slot->ram_copy_size, crc);
        EspbAotLoadOptions opts = espb_aot_default_load_options();
        if (spec->exec_policy == ESPB_MGR_EXEC_AOT_XIP_ONLY) {
            opts.policy = ESPB_AOT_POLICY_XIP_ONLY;
            opts.allow_jit_fallback = false;
            opts.allow_interp_fallback = false;
        } else if (spec->exec_policy == ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE) {
            opts.policy = ESPB_AOT_POLICY_FORCE_RECOMPILE;
            opts.allow_jit_fallback = false;
            opts.allow_interp_fallback = false;
        } else {
            opts.policy = ESPB_AOT_POLICY_AUTO;
        }
        res = espb_aot_load_or_compile(&src, &opts, &slot->aot_rt);
        if (res != ESPB_OK) {
            free(slot->ram_copy);
            memset(slot, 0, sizeof(*slot));
            slot->src_map.page_map_slot = -1;
            mgr_unlock(mgr);
            return res;
        }
        slot->kind = ESPB_MGR_SLOT_AOT;
        slot->in_use = true;
    } else
#endif
    {
        res = espb_parse_module(&slot->module, slot->ram_copy, slot->ram_copy_size);
        if (res != ESPB_OK || !slot->module) {
            slot->in_use = true;
            release_slot_locked(mgr, slot);
            mgr_unlock(mgr);
            return (res != ESPB_OK) ? res : ESPB_ERR_PARSE_ERROR;
        }
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
        if (spec->exec_policy == ESPB_MGR_EXEC_INTERP) {
            espb_aot_set_jit_precompile_suppressed(true);
        }
#endif
        res = espb_instantiate(&slot->instance, slot->module);
#if defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT
        if (spec->exec_policy == ESPB_MGR_EXEC_INTERP) {
            espb_aot_set_jit_precompile_suppressed(false);
        }
#endif
        if (res != ESPB_OK || !slot->instance) {
            slot->in_use = true;
            release_slot_locked(mgr, slot);
            mgr_unlock(mgr);
            return (res != ESPB_OK) ? res : ESPB_ERR_RUNTIME_ERROR;
        }
#if defined(CONFIG_ESPB_JIT_ENABLED) && CONFIG_ESPB_JIT_ENABLED
        if (spec->exec_policy == ESPB_MGR_EXEC_JIT && slot->instance->jit_hot_function_count == 0u) {
            (void)espb_jit_precompile_selected_functions(slot->instance, NULL);
        }
#endif
        slot->kind = ESPB_MGR_SLOT_STANDARD;
        slot->in_use = true;
    }

    if (spec->entry_name && spec->entry_name[0] != '\0') {
        res = call_slot_export_locked(slot, spec->entry_name, args, num_args, out_result);
    }

    if (spec->role == ESPB_MGR_ROLE_ONESHOT || res != ESPB_OK) {
        release_slot_locked(mgr, slot);
    }
    mgr_unlock(mgr);
    return res;
}

EspbResult espb_mgr_run_module(EspbManager *mgr,
                               uint32_t module_id,
                               const Value *args,
                               uint32_t num_args,
                               Value *out_result) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    const EspbResult res = run_module_locked(mgr, module_id, args, num_args, out_result, 0u);
    mgr_unlock(mgr);
    return res;
}

static int compare_manifest_order(const void *a, const void *b) {
    const EspbMgrManifestEntry *ea = *(const EspbMgrManifestEntry *const *)a;
    const EspbMgrManifestEntry *eb = *(const EspbMgrManifestEntry *const *)b;
    if (ea->order != eb->order) {
        return (ea->order < eb->order) ? -1 : 1;
    }
    if (ea->module_id != eb->module_id) {
        return (ea->module_id < eb->module_id) ? -1 : 1;
    }
    return 0;
}

EspbResult espb_mgr_run_sequence(EspbManager *mgr, uint32_t *out_executed_count) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    const EspbMgrManifestEntry *list[ESPB_MGR_MAX_MANIFEST_ENTRIES];
    uint32_t n = 0u;
    for (uint16_t i = 0; i < mgr->manifest.count; ++i) {
        const EspbMgrManifestEntry *e = &mgr->manifest.entries[i];
        if ((e->flags & ESPB_MGR_FLAG_ENABLED) != 0u &&
            (e->flags & ESPB_MGR_FLAG_AUTO_START) != 0u &&
            (e->flags & ESPB_MGR_FLAG_QUARANTINE) == 0u) {
            list[n++] = e;
        }
    }
    if (n > 1u) {
        qsort(list, n, sizeof(list[0]), compare_manifest_order);
    }

    uint32_t executed = 0u;
    EspbResult first_err = ESPB_OK;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t mod_id = list[i]->module_id;
        const EspbResult r = run_module_locked(mgr, mod_id, NULL, 0u, NULL, 0u);
        if (r == ESPB_OK) {
            executed++;
        } else if (first_err == ESPB_OK) {
            first_err = r;
            ESP_LOGW(TAG, "Sequence module 0x%08lx failed: %d", (unsigned long)mod_id, (int)r);
        }
    }
    if (out_executed_count) {
        *out_executed_count = executed;
    }
    mgr_unlock(mgr);
    return first_err;
}

EspbResult espb_mgr_call_export(EspbManager *mgr,
                                uint32_t module_id,
                                const char *func_name,
                                const Value *args,
                                uint32_t num_args,
                                Value *results) {
    if (!mgr || !mgr->initialized || !func_name || !func_name[0]) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    if (mgr_is_shutting_down(mgr)) {
        mgr_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }
    EspbMgrActiveSlot *slot = find_active_slot(mgr, module_id);
    if (!slot) {
        mgr_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    const EspbResult res = call_slot_export_locked(slot, func_name, args, num_args, results);
    mgr_unlock(mgr);
    return res;
}

static void snapshot_active_ids_locked(const EspbManager *mgr,
                                     uint32_t *out_ids,
                                     uint32_t *out_count) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            if (out_ids) {
                out_ids[n] = mgr->slots[i].module_id;
            }
            n++;
        }
    }
    if (out_count) {
        *out_count = n;
    }
}

static void rollback_transition_locked(EspbManager *mgr,
                                       const uint32_t *started_ids,
                                       uint32_t started_n,
                                       const uint32_t *stopped_ids,
                                       uint32_t stopped_n,
                                       EspbMgrTransReport *report) {
    bool rb_ok = true;
    EspbResult rb_err = ESPB_OK;
    uint32_t restored = 0u;

    for (int32_t i = (int32_t)started_n - 1; i >= 0; --i) {
        if (find_active_slot(mgr, started_ids[i]) == NULL) {
            continue;
        }
        const EspbResult sr = stop_module_tree_locked(
            mgr, started_ids[i], true, ESPB_MGR_STOP_REASON_STOP, NULL, 0u, NULL, 0u);
        if (sr != ESPB_OK && sr != ESPB_ERR_SECTION_NOT_FOUND) {
            rb_ok = false;
            if (rb_err == ESPB_OK) rb_err = sr;
            ESP_LOGE(TAG, "rollback stop failed for 0x%08lx: %d",
                     (unsigned long)started_ids[i], (int)sr);
        }
    }
    for (int32_t i = (int32_t)stopped_n - 1; i >= 0; --i) {
        if (find_active_slot(mgr, stopped_ids[i]) != NULL) {
            continue;
        }
        if (find_manifest_idx(&mgr->manifest, stopped_ids[i]) >= 0) {
            const EspbResult rr = run_module_locked(mgr, stopped_ids[i], NULL, 0u, NULL, 0u);
            if (rr != ESPB_OK) {
                rb_ok = false;
                if (rb_err == ESPB_OK) rb_err = rr;
                ESP_LOGE(TAG, "rollback restart failed for 0x%08lx: %d",
                         (unsigned long)stopped_ids[i], (int)rr);
            } else {
                restored++;
            }
        } else {
            rb_ok = false;
            if (rb_err == ESPB_OK) rb_err = ESPB_ERR_SECTION_NOT_FOUND;
            ESP_LOGW(TAG, "rollback cannot restart ephemeral RAM module 0x%08lx",
                     (unsigned long)stopped_ids[i]);
        }
    }

    if (report) {
        report->rollback_attempted = true;
        report->rollback_ok = rb_ok;
        report->rollback_error = rb_err;
        report->restored_count = restored;
    }
}

EspbResult espb_mgr_stop_module_ex(EspbManager *mgr, uint32_t module_id, uint32_t trans_flags) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    const bool cascade = (trans_flags & ESPB_MGR_TRANS_CASCADE) != 0u;
    const bool rollback = (trans_flags & ESPB_MGR_TRANS_ROLLBACK) != 0u;
    uint32_t stopped_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
    uint32_t stopped_n = 0u;
    const EspbResult res = stop_module_tree_locked(
        mgr, module_id, cascade, ESPB_MGR_STOP_REASON_STOP,
        rollback ? stopped_ids : NULL,
        rollback ? ESPB_MGR_MAX_ACTIVE_SLOTS : 0u,
        rollback ? &stopped_n : NULL, 0u);
    if (res != ESPB_OK && rollback && stopped_n > 0u) {
        rollback_transition_locked(mgr, NULL, 0u, stopped_ids, stopped_n, NULL);
    }
    mgr_unlock(mgr);
    return res;
}

EspbResult espb_mgr_stop_module(EspbManager *mgr, uint32_t module_id) {
    return espb_mgr_stop_module_ex(mgr, module_id, 0u);
}

static void update_manifest_auto_start_locked(EspbManager *mgr,
                                              const uint32_t *enable_ids,
                                              uint32_t enable_count,
                                              const uint32_t *disable_ids,
                                              uint32_t disable_count) {
    EspbMgrManifest *next = (EspbMgrManifest *)malloc(sizeof(EspbMgrManifest));
    if (!next) {
        return;
    }
    *next = mgr->manifest;
    bool changed = false;
    for (uint16_t i = 0u; i < next->count; ++i) {
        const uint32_t id = next->entries[i].module_id;
        for (uint32_t d = 0u; d < disable_count; ++d) {
            if (id == disable_ids[d] && (next->entries[i].flags & ESPB_MGR_FLAG_AUTO_START) != 0u) {
                next->entries[i].flags &= (uint8_t)~ESPB_MGR_FLAG_AUTO_START;
                changed = true;
            }
        }
        for (uint32_t e = 0u; e < enable_count; ++e) {
            if (id == enable_ids[e]) {
                const uint8_t want = (uint8_t)(ESPB_MGR_FLAG_ENABLED | ESPB_MGR_FLAG_AUTO_START);
                if ((next->entries[i].flags & want) != want) {
                    next->entries[i].flags |= want;
                    changed = true;
                }
            }
        }
    }
    if (changed) {
        (void)save_manifest_locked(mgr, next);
    }
    free(next);
}

EspbResult espb_mgr_switch_module_ex(EspbManager *mgr,
                                     uint32_t old_module_id,
                                     uint32_t new_module_id,
                                     uint32_t trans_flags,
                                     const Value *args,
                                     uint32_t num_args,
                                     Value *out_result,
                                     EspbMgrTransReport *out_report) {
    if (out_report) {
        memset(out_report, 0, sizeof(*out_report));
        out_report->rollback_ok = true;
    }
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr) || new_module_id == 0u) {
        if (out_report) {
            out_report->orig_result = ESPB_ERR_INVALID_OPERAND;
            out_report->failed_module_id = new_module_id;
        }
        return ESPB_ERR_INVALID_OPERAND;
    }
    mgr_lock(mgr);
    if (find_manifest_idx(&mgr->manifest, new_module_id) < 0) {
        if (out_report) {
            out_report->orig_result = ESPB_ERR_SECTION_NOT_FOUND;
            out_report->failed_module_id = new_module_id;
            snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
        }
        mgr_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }

    uint32_t stopped_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
    uint32_t stopped_n = 0u;
    const bool cascade = (trans_flags & ESPB_MGR_TRANS_CASCADE) != 0u;
    const bool rollback = (trans_flags & ESPB_MGR_TRANS_ROLLBACK) != 0u;
    const bool persist = (trans_flags & ESPB_MGR_TRANS_PERSIST) != 0u;

    if (old_module_id != 0u && old_module_id != new_module_id &&
        find_active_slot(mgr, old_module_id) != NULL) {
        const EspbResult sr = stop_module_tree_locked(
            mgr, old_module_id, cascade, ESPB_MGR_STOP_REASON_UPDATE, stopped_ids, ESPB_MGR_MAX_ACTIVE_SLOTS, &stopped_n, 0u);
        if (sr != ESPB_OK) {
            if (out_report) {
                out_report->orig_result = sr;
                out_report->failed_module_id = old_module_id;
                out_report->stopped_count = stopped_n;
            }
            if (rollback && stopped_n > 0u) {
                rollback_transition_locked(mgr, NULL, 0u, stopped_ids, stopped_n, out_report);
            }
            if (out_report) {
                snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
            }
            mgr_unlock(mgr);
            return sr;
        }
    }

    const EspbResult rr = run_module_locked(mgr, new_module_id, args, num_args, out_result, 0u);
    if (rr != ESPB_OK) {
        if (out_report) {
            out_report->orig_result = rr;
            out_report->failed_module_id = new_module_id;
            out_report->stopped_count = stopped_n;
        }
        if (rollback) {
            rollback_transition_locked(mgr, NULL, 0u, stopped_ids, stopped_n, out_report);
        }
        if (out_report) {
            snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
        }
        mgr_unlock(mgr);
        return rr;
    }

    if (persist) {
        update_manifest_auto_start_locked(
            mgr, &new_module_id, 1u,
            (old_module_id != 0u && old_module_id != new_module_id) ? &old_module_id : NULL,
            (old_module_id != 0u && old_module_id != new_module_id) ? 1u : 0u);
    }
    if (out_report) {
        out_report->orig_result = ESPB_OK;
        out_report->started_count = 1u;
        out_report->stopped_count = stopped_n;
        snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
    }
    mgr_unlock(mgr);
    return ESPB_OK;
}

EspbResult espb_mgr_switch_module(EspbManager *mgr,
                                  uint32_t old_module_id,
                                  uint32_t new_module_id,
                                  uint32_t trans_flags,
                                  const Value *args,
                                  uint32_t num_args,
                                  Value *out_result) {
    return espb_mgr_switch_module_ex(
        mgr, old_module_id, new_module_id, trans_flags, args, num_args, out_result, NULL);
}

static bool id_in_list(const uint32_t *ids, uint32_t count, uint32_t id) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (ids[i] == id) {
            return true;
        }
    }
    return false;
}

static void append_keep_id(uint32_t *keep_ids, uint32_t *io_n, uint32_t max_n, uint32_t id) {
    if (id != 0u && *io_n < max_n && !id_in_list(keep_ids, *io_n, id)) {
        keep_ids[(*io_n)++] = id;
    }
}

EspbResult espb_mgr_activate_set_ex(EspbManager *mgr,
                                    const uint32_t *target_ids,
                                    uint32_t target_count,
                                    uint32_t trans_flags,
                                    uint32_t *out_started,
                                    uint32_t *out_stopped,
                                    EspbMgrTransReport *out_report) {
    if (out_report) {
        memset(out_report, 0, sizeof(*out_report));
        out_report->rollback_ok = true;
    }
    if (out_started) *out_started = 0u;
    if (out_stopped) *out_stopped = 0u;
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        if (out_report) out_report->orig_result = ESPB_ERR_INVALID_STATE;
        return ESPB_ERR_INVALID_STATE;
    }
    if (target_count > 0u && !target_ids) {
        if (out_report) out_report->orig_result = ESPB_ERR_INVALID_OPERAND;
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (target_count > ESPB_MGR_MAX_ACTIVE_SLOTS) {
        if (out_report) out_report->orig_result = ESPB_ERR_OUT_OF_MEMORY;
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    mgr_lock(mgr);
    /* Validate target manifest entries upfront before stopping anything. */
    const EspbMgrManifestEntry *ordered[ESPB_MGR_MAX_ACTIVE_SLOTS];
    for (uint32_t i = 0u; i < target_count; ++i) {
        const int32_t idx = find_manifest_idx(&mgr->manifest, target_ids[i]);
        if (idx < 0) {
            if (out_report) {
                out_report->orig_result = ESPB_ERR_SECTION_NOT_FOUND;
                out_report->failed_module_id = target_ids[i];
                snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
            }
            mgr_unlock(mgr);
            return ESPB_ERR_SECTION_NOT_FOUND;
        }
        ordered[i] = &mgr->manifest.entries[idx];
    }
    if (target_count > 1u) {
        qsort(ordered, target_count, sizeof(ordered[0]), compare_manifest_order);
    }

    const bool stop_others = (trans_flags & ESPB_MGR_TRANS_STOP_OTHERS) != 0u;
    const bool cascade = (trans_flags & ESPB_MGR_TRANS_CASCADE) != 0u;
    const bool rollback = (trans_flags & ESPB_MGR_TRANS_ROLLBACK) != 0u;
    const bool persist = (trans_flags & ESPB_MGR_TRANS_PERSIST) != 0u;

    uint32_t stopped_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
    uint32_t stopped_n = 0u;
    uint32_t started_ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
    uint32_t started_n = 0u;

    if (stop_others) {
        /* Build closure of target_ids + manifest depends_on + active slot depends_on
         * + live contract method bindings & callback subscriptions so no needed provider
         * is stopped by STOP_OTHERS (even ephemeral RAM providers). */
        enum { kMaxKeep = ESPB_MGR_MAX_MANIFEST_ENTRIES + ESPB_MGR_MAX_ACTIVE_SLOTS };
        uint32_t keep_ids[kMaxKeep];
        uint32_t keep_n = 0u;
        for (uint32_t i = 0u; i < target_count; ++i) {
            append_keep_id(keep_ids, &keep_n, kMaxKeep, ordered[i]->module_id);
        }
        for (uint32_t qi = 0u; qi < keep_n; ++qi) {
            const uint32_t id = keep_ids[qi];
            const int32_t mi = find_manifest_idx(&mgr->manifest, id);
            if (mi >= 0) {
                for (uint32_t d = 0u; d < ESPB_MGR_MAX_DEPS; ++d) {
                    append_keep_id(keep_ids, &keep_n, kMaxKeep,
                                   mgr->manifest.entries[mi].depends_on[d]);
                }
            }
            const EspbMgrActiveSlot *as = find_active_slot(mgr, id);
            if (as) {
                for (uint32_t d = 0u; d < ESPB_MGR_MAX_DEPS; ++d) {
                    append_keep_id(keep_ids, &keep_n, kMaxKeep, as->depends_on[d]);
                }
                uint32_t live_provs[ESPB_MGR_MAX_ACTIVE_SLOTS];
                const uint32_t lp_n = espb_contract_internal_list_providers_locked(
                    mgr, id, live_provs, ESPB_MGR_MAX_ACTIVE_SLOTS);
                for (uint32_t p = 0u; p < lp_n; ++p) {
                    append_keep_id(keep_ids, &keep_n, kMaxKeep, live_provs[p]);
                }
            }
        }

        uint32_t to_stop[ESPB_MGR_MAX_ACTIVE_SLOTS];
        uint32_t to_stop_n = 0u;
        for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
            if (mgr->slots[i].in_use && !id_in_list(keep_ids, keep_n, mgr->slots[i].module_id)) {
                to_stop[to_stop_n++] = mgr->slots[i].module_id;
            }
        }
        for (uint32_t i = 0u; i < to_stop_n; ++i) {
            if (find_active_slot(mgr, to_stop[i]) == NULL) {
                continue;
            }
            const EspbResult sr = stop_module_tree_locked(
                mgr, to_stop[i], cascade, ESPB_MGR_STOP_REASON_STOP, stopped_ids, ESPB_MGR_MAX_ACTIVE_SLOTS, &stopped_n, 0u);
            if (sr != ESPB_OK && sr != ESPB_ERR_SECTION_NOT_FOUND) {
                if (out_report) {
                    out_report->orig_result = sr;
                    out_report->failed_module_id = to_stop[i];
                    out_report->stopped_count = stopped_n;
                }
                if (rollback) {
                    rollback_transition_locked(mgr, NULL, 0u, stopped_ids, stopped_n, out_report);
                }
                if (out_report) {
                    snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
                }
                mgr_unlock(mgr);
                return sr;
            }
        }
    }

    EspbResult err = ESPB_OK;
    uint32_t failed_id = 0u;
    for (uint32_t i = 0u; i < target_count; ++i) {
        const uint32_t id = ordered[i]->module_id;
        if (find_active_slot(mgr, id) != NULL) {
            continue;
        }
        const EspbResult rr = run_module_locked(mgr, id, NULL, 0u, NULL, 0u);
        if (rr != ESPB_OK) {
            err = rr;
            failed_id = id;
            break;
        }
        if (started_n < ESPB_MGR_MAX_ACTIVE_SLOTS) {
            started_ids[started_n++] = id;
        }
    }

    if (err != ESPB_OK) {
        if (out_report) {
            out_report->orig_result = err;
            out_report->failed_module_id = failed_id;
            out_report->started_count = started_n;
            out_report->stopped_count = stopped_n;
        }
        if (rollback) {
            rollback_transition_locked(
                mgr, started_ids, started_n, stopped_ids, stopped_n, out_report);
        }
        if (out_report) {
            snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
        }
        mgr_unlock(mgr);
        return err;
    }

    if (persist) {
        uint32_t disable_ids[ESPB_MGR_MAX_MANIFEST_ENTRIES];
        uint32_t disable_n = 0u;
        if (stop_others) {
            for (uint16_t i = 0u; i < mgr->manifest.count; ++i) {
                const uint32_t id = mgr->manifest.entries[i].module_id;
                if (!id_in_list(target_ids, target_count, id)) {
                    disable_ids[disable_n++] = id;
                }
            }
        }
        update_manifest_auto_start_locked(mgr, target_ids, target_count, disable_ids, disable_n);
    }

    if (out_started) *out_started = started_n;
    if (out_stopped) *out_stopped = stopped_n;
    if (out_report) {
        out_report->orig_result = ESPB_OK;
        out_report->started_count = started_n;
        out_report->stopped_count = stopped_n;
        snapshot_active_ids_locked(mgr, out_report->active_ids, &out_report->active_count);
    }
    mgr_unlock(mgr);
    return ESPB_OK;
}

EspbResult espb_mgr_activate_set(EspbManager *mgr,
                                 const uint32_t *target_ids,
                                 uint32_t target_count,
                                 uint32_t trans_flags,
                                 uint32_t *out_started,
                                 uint32_t *out_stopped) {
    return espb_mgr_activate_set_ex(
        mgr, target_ids, target_count, trans_flags, out_started, out_stopped, NULL);
}

EspbResult espb_mgr_stop_all(EspbManager *mgr) {
    if (!mgr || !mgr->initialized || mgr_is_shutting_down(mgr)) {
        return ESPB_ERR_INVALID_STATE;
    }
    mgr_lock(mgr);
    uint32_t gens[ESPB_MGR_MAX_ACTIVE_SLOTS];
    memset(gens, 0, sizeof(gens));
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            signal_slot_stop_locked(mgr, &mgr->slots[i], ESPB_MGR_STOP_REASON_STOP);
            gens[i] = mgr->slots[i].slot_gen;
        }
    }
    drain_workers_locked(mgr, gens);
    bool any_busy = false;
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (gens[i] == 0u || !mgr->slots[i].in_use || mgr->slots[i].slot_gen != gens[i]) {
            continue;
        }
        const uint32_t rem = __atomic_load_n(&mgr->slots[i].worker_count, __ATOMIC_ACQUIRE);
        if (rem > 0u) {
            ESP_LOGW(TAG, "stop_all timeout for 0x%08lx (%u worker(s) still running); slot retained",
                     (unsigned long)mgr->slots[i].module_id, (unsigned)rem);
            any_busy = true;
            continue;
        }
        if (mgr->slots[i].deinit_name[0] != '\0') {
            const EspbResult dr = call_slot_export_locked(
                &mgr->slots[i], mgr->slots[i].deinit_name, NULL, 0u, NULL);
            if (dr != ESPB_OK && dr != ESPB_ERR_INVALID_FUNC_INDEX) {
                ESP_LOGW(TAG, "deinit '%s' for 0x%08lx returned %d",
                         mgr->slots[i].deinit_name,
                         (unsigned long)mgr->slots[i].module_id, (int)dr);
            }
            mgr->slots[i].deinit_name[0] = '\0';
        }
    }
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (gens[i] != 0u && mgr->slots[i].in_use && mgr->slots[i].slot_gen == gens[i] &&
            __atomic_load_n(&mgr->slots[i].worker_count, __ATOMIC_ACQUIRE) == 0u) {
            espb_contract_internal_cleanup_consumer_locked(mgr, &mgr->slots[i]);
        }
    }
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (gens[i] != 0u && mgr->slots[i].in_use && mgr->slots[i].slot_gen == gens[i] &&
            __atomic_load_n(&mgr->slots[i].worker_count, __ATOMIC_ACQUIRE) == 0u) {
            release_slot_locked(mgr, &mgr->slots[i]);
        }
    }
    mgr_unlock(mgr);
    return any_busy ? ESPB_ERR_INVALID_STATE : ESPB_OK;
}

uint32_t espb_mgr_get_active_count(EspbManager *mgr) {
    if (!mgr || !mgr->initialized) {
        return 0u;
    }
    mgr_lock(mgr);
    uint32_t count = 0u;
    for (uint32_t i = 0; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        if (mgr->slots[i].in_use) {
            count++;
        }
    }
    mgr_unlock(mgr);
    return count;
}

static bool mgr_queue_submit_begin(EspbManager *mgr, QueueHandle_t *out_queue) {
    if (!mgr || !out_queue || mgr_is_shutting_down(mgr)) return false;
    __atomic_add_fetch(&mgr->queue_submitters, 1u, __ATOMIC_ACQ_REL);
    if (mgr_is_shutting_down(mgr) || !mgr->cmd_queue) {
        __atomic_sub_fetch(&mgr->queue_submitters, 1u, __ATOMIC_RELEASE);
        return false;
    }
    *out_queue = mgr->cmd_queue;
    return true;
}
static void mgr_queue_submit_end(EspbManager *mgr) {
    __atomic_sub_fetch(&mgr->queue_submitters, 1u, __ATOMIC_RELEASE);
}

EspbResult espb_mgr_enqueue_run_sequence(EspbManager *mgr, TickType_t wait_ticks) {
    QueueHandle_t queue = NULL;
    if (!mgr || !mgr->initialized || !mgr_queue_submit_begin(mgr, &queue)) return ESPB_ERR_INVALID_STATE;
    const EspbMgrCmd cmd = { .type = MGR_CMD_RUN_SEQUENCE, .module_id = 0u };
    const BaseType_t sent = xQueueSend(queue, &cmd, wait_ticks);
    mgr_queue_submit_end(mgr);
    return sent == pdTRUE ? ESPB_OK : ESPB_ERR_OUT_OF_MEMORY;
}
EspbResult espb_mgr_enqueue_run_module(EspbManager *mgr, uint32_t module_id, TickType_t wait_ticks) {
    QueueHandle_t queue = NULL;
    if (!mgr || !mgr->initialized || !mgr_queue_submit_begin(mgr, &queue)) return ESPB_ERR_INVALID_STATE;
    const EspbMgrCmd cmd = { .type = MGR_CMD_RUN_MODULE, .module_id = module_id };
    const BaseType_t sent = xQueueSend(queue, &cmd, wait_ticks);
    mgr_queue_submit_end(mgr);
    return sent == pdTRUE ? ESPB_OK : ESPB_ERR_OUT_OF_MEMORY;
}
EspbResult espb_mgr_enqueue_stop_all(EspbManager *mgr, TickType_t wait_ticks) {
    QueueHandle_t queue = NULL;
    if (!mgr || !mgr->initialized || !mgr_queue_submit_begin(mgr, &queue)) return ESPB_ERR_INVALID_STATE;
    const EspbMgrCmd cmd = { .type = MGR_CMD_STOP_ALL, .module_id = 0u };
    const BaseType_t sent = xQueueSend(queue, &cmd, wait_ticks);
    mgr_queue_submit_end(mgr);
    return sent == pdTRUE ? ESPB_OK : ESPB_ERR_OUT_OF_MEMORY;
}

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

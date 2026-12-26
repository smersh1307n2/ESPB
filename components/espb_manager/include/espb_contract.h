/*
 * espb_contract - Opt-in module contract & service registry for espb_manager.
 *
 * Design:
 *   - Every module starts with an empty contract (slot->contract == NULL,
 *     0 bytes of heap overhead).
 *   - Modules opt in cleanly by registering only what they want to expose
 *     (exported module functions, native C callbacks, or subscribable
 *     callback/event slots) using either individual calls or a declarative
 *     table macro.
 *   - Consumers (firmware or other resident modules) bind once by module_id
 *     and method_id (or name) to obtain an O(1) cached handle with generation
 *     validation and refcount unload protection.
 *   - Works uniformly across INTERP, JIT, BOTH, and AOT modules without
 *     changing the .espb binary format or EspbInstance ABI.
 */
#pragma once

#include "sdkconfig.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "espb_interpreter.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_CONTRACT_DEFAULT_VERSION 1u
#define ESPB_CONTRACT_NAME_LEN        24u
#define ESPB_CONTRACT_EXPORT_LEN      32u
#define ESPB_CONTRACT_HOST_ID         0u
#define ESPB_CONTRACT_SLOT_STOP       0xFF00u /* Optional callback slot emitted with stop reason on stop/switch/remove */

typedef struct EspbManager EspbManager;
typedef struct EspbContract EspbContract;

typedef enum {
    ESPB_CONTRACT_KIND_NONE          = 0,
    ESPB_CONTRACT_KIND_EXPORT_FN     = 1, /* Module export (INTERP / JIT / BOTH / AOT) */
    ESPB_CONTRACT_KIND_NATIVE_FN     = 2, /* Direct native C function + ctx */
    ESPB_CONTRACT_KIND_CALLBACK_SLOT = 3, /* Subscribable event / callback slot */
} EspbContractKind;

typedef EspbResult (*EspbContractNativeFn)(void *ctx,
                                           const Value *args,
                                           uint32_t num_args,
                                           Value *out_result);

typedef struct {
    uint16_t method_id;
    uint8_t  kind;                /* EspbContractKind */
    const char *name;             /* Optional name for bind-by-name / diagnostics */
    const char *export_name;      /* Required for ESPB_CONTRACT_KIND_EXPORT_FN */
    EspbContractNativeFn native_fn; /* Required for ESPB_CONTRACT_KIND_NATIVE_FN */
    void *native_ctx;             /* Optional ctx for ESPB_CONTRACT_KIND_NATIVE_FN */
} EspbContractDesc;

#define ESPB_CONTRACT_EXPORT_FN(_id, _name, _export_fn_name) \
    { (uint16_t)(_id), (uint8_t)ESPB_CONTRACT_KIND_EXPORT_FN, (_name), (_export_fn_name), NULL, NULL }

#define ESPB_CONTRACT_NATIVE_FN(_id, _name, _fn, _ctx) \
    { (uint16_t)(_id), (uint8_t)ESPB_CONTRACT_KIND_NATIVE_FN, (_name), NULL, (_fn), (_ctx) }

#define ESPB_CONTRACT_CB_SLOT(_id, _name) \
    { (uint16_t)(_id), (uint8_t)ESPB_CONTRACT_KIND_CALLBACK_SLOT, (_name), NULL, NULL, NULL }

typedef struct {
    uint32_t provider_id;
    uint32_t owner_id;     /* ESPB_CONTRACT_HOST_ID (0) for firmware, else consumer module_id */
    uint32_t generation;
    uint16_t method_id;
    uint16_t entry_index;
    uint8_t  slot_index;
    uint8_t  valid;
} EspbContractHandle;

typedef struct {
    uint32_t provider_id;
    uint32_t subscriber_id; /* ESPB_CONTRACT_HOST_ID (0) for firmware, else subscriber module_id */
    uint32_t generation;
    uint32_t sub_id;
    uint16_t slot_method_id;
    uint16_t entry_index;
    uint8_t  provider_slot;
    uint8_t  valid;
} EspbContractSubHandle;

/* --- Provider-side opt-in contract registration --- */
bool     espb_mgr_contract_is_empty(EspbManager *mgr, uint32_t module_id);
uint32_t espb_mgr_contract_get_count(EspbManager *mgr, uint32_t module_id);
uint32_t espb_mgr_contract_get_refcount(EspbManager *mgr, uint32_t module_id);
uint16_t espb_mgr_contract_get_abi_version(EspbManager *mgr, uint32_t module_id);

EspbResult espb_mgr_contract_set_version(EspbManager *mgr,
                                         uint32_t module_id,
                                         uint16_t abi_version);

EspbResult espb_mgr_contract_export_fn(EspbManager *mgr,
                                       uint32_t module_id,
                                       uint16_t method_id,
                                       const char *name,
                                       const char *export_name);

EspbResult espb_mgr_contract_export_native(EspbManager *mgr,
                                           uint32_t module_id,
                                           uint16_t method_id,
                                           const char *name,
                                           EspbContractNativeFn fn,
                                           void *ctx);

EspbResult espb_mgr_contract_add_cb_slot(EspbManager *mgr,
                                         uint32_t module_id,
                                         uint16_t method_id,
                                         const char *name);

EspbResult espb_mgr_contract_register_table(EspbManager *mgr,
                                            uint32_t module_id,
                                            uint16_t abi_version,
                                            const EspbContractDesc *descs,
                                            uint32_t count);

EspbResult espb_mgr_contract_clear(EspbManager *mgr, uint32_t module_id);

/* --- Consumer-side bind / unbind / O(1) call --- */
EspbResult espb_mgr_contract_bind(EspbManager *mgr,
                                  uint32_t owner_id,
                                  uint32_t provider_id,
                                  uint16_t min_abi_version,
                                  uint16_t method_id,
                                  EspbContractHandle *out_handle);

EspbResult espb_mgr_contract_bind_by_name(EspbManager *mgr,
                                          uint32_t owner_id,
                                          uint32_t provider_id,
                                          uint16_t min_abi_version,
                                          const char *name,
                                          EspbContractHandle *out_handle);

void espb_mgr_contract_unbind(EspbManager *mgr, EspbContractHandle *handle);

EspbResult espb_mgr_contract_call(EspbManager *mgr,
                                  const EspbContractHandle *handle,
                                  const Value *args,
                                  uint32_t num_args,
                                  Value *out_result);

/* --- Callback slot pub/sub (auto-unsubscribed when subscriber stops) --- */
EspbResult espb_mgr_contract_subscribe_native(EspbManager *mgr,
                                              uint32_t subscriber_id,
                                              uint32_t provider_id,
                                              uint16_t slot_method_id,
                                              EspbContractNativeFn fn,
                                              void *ctx,
                                              EspbContractSubHandle *out_sub);

EspbResult espb_mgr_contract_subscribe_export(EspbManager *mgr,
                                              uint32_t subscriber_id,
                                              uint32_t provider_id,
                                              uint16_t slot_method_id,
                                              const char *export_name,
                                              EspbContractSubHandle *out_sub);

void espb_mgr_contract_unsubscribe(EspbManager *mgr, EspbContractSubHandle *sub);

EspbResult espb_mgr_contract_emit(EspbManager *mgr,
                                  uint32_t provider_id,
                                  uint16_t slot_method_id,
                                  const Value *args,
                                  uint32_t num_args);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

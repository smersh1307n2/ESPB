/*
 * espb_contract_host - Host symbol bridge allowing .espb bytecode modules to
 * use espb_contract directly without per-module glue code in the firmware.
 *
 * Usage (firmware, once at startup):
 *   espb_contract_host_bind_manager(&mgr);
 *   espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM);
 *
 * Usage (inside .espb module, importing from module_num = 2 or fallback from 0):
 *   espb_c_set_version(MY_MOD_ID, 1);
 *   espb_c_export_fn(MY_MOD_ID, 1, "run", "app_main");
 *   int32_t h = espb_c_bind(MY_MOD_ID, OTHER_MOD_ID, 1, 1);
 *   espb_c_call_i32(h, 2, 19, 23, 0, &out);
 */
#pragma once

#include "sdkconfig.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "espb_contract.h"
#include "espb_host_symbols.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_CONTRACT_HOST_MODULE_NUM  2u
#define ESPB_CONTRACT_HOST_MAX_HANDLES 32u
#define ESPB_CONTRACT_HOST_MAX_SUBS    32u

/* Bind/unbind the EspbManager instance served by the espb_c_* host functions. */
void espb_contract_host_bind_manager(EspbManager *mgr);
void espb_contract_host_unbind_if_matches(EspbManager *mgr);
void espb_contract_host_cleanup_owner(EspbManager *mgr, uint32_t owner_id);
EspbManager *espb_contract_host_get_manager(void);

/* Symbol table registration for espb_register_symbol_table(). */
const EspbSymbol *espb_contract_host_get_symbols(void);
void espb_contract_host_register_symbols(uint8_t module_num);

/* Bytecode-callable host functions (pure scalar/pointer ABI for INTERP/JIT/AOT). */
int32_t  espb_c_set_version(uint32_t module_id, uint32_t abi_version);
int32_t  espb_c_export_fn(uint32_t module_id, uint32_t method_id, const char *name, const char *export_name);
int32_t  espb_c_add_cb_slot(uint32_t module_id, uint32_t method_id, const char *name);
int32_t  espb_c_is_empty(uint32_t module_id);
uint32_t espb_c_refcount(uint32_t module_id);

int32_t  espb_c_bind(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, uint32_t method_id);
int32_t  espb_c_bind_name(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, const char *name);
void     espb_c_unbind(int32_t handle_id);

int32_t  espb_c_call_i32(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int32_t *out_i32);
int32_t  espb_c_call_i64(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int64_t *out_i64);
int32_t  espb_c_call_ptr(int32_t handle_id, int32_t argc, uintptr_t a0, uintptr_t a1, uintptr_t a2, int32_t *out_i32);

int32_t  espb_c_subscribe(uint32_t subscriber_id, uint32_t provider_id, uint32_t slot_method_id, const char *export_name);
void     espb_c_unsubscribe(int32_t sub_id);
int32_t  espb_c_emit_i32(uint32_t provider_id, uint32_t slot_method_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2);
int32_t  espb_c_should_stop(uint32_t module_id);
uint32_t espb_c_stop_reason(uint32_t module_id);
int32_t  espb_c_worker_enter(uint32_t module_id);
void     espb_c_worker_leave(int32_t worker_token);
int32_t  espb_c_worker_should_stop(int32_t worker_token);
uint32_t espb_c_worker_stop_reason(int32_t worker_token);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

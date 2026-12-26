/*
 * espb_contract_api.h - Standalone C declarations for .espb modules built
 * via ESP32_PRJ_TO_LLVM (.c -> .bc) and projects/llvm_espb (.bc -> .espb).
 *
 * Copy this single header into your ESP32_PRJ_TO_LLVM module (main/ or include/).
 * Do NOT add espb_contract_host.c, espb_manager.h, or ESP-IDF headers there:
 * the implementation lives in the host firmware and is registered once via
 *   espb_contract_host_bind_manager(&mgr);
 *   espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM);
 *
 * Resolution note:
 *   llvm_espb emits ordinary external C declarations with module_num = 0.
 *   In espb_host_symbols.c, when a symbol is not found in table 0, lookup
 *   automatically falls back to tables 1..255 and finds module_num = 2.
 *   Do not reorder existing entries in custom_fast.sym / idf_fast.sym.
 */
#ifndef ESPB_CONTRACT_API_H
#define ESPB_CONTRACT_API_H

#include <stdint.h>

#define ESPB_CONTRACT_OK 0

/* Cooperative shutdown reasons passed via espb_c_stop_reason() / ESPB_SLOT_STOP */
#define ESPB_STOP_NONE   0u
#define ESPB_STOP_STOP   1u /* Normal stop / stop_all / activate_set */
#define ESPB_STOP_UPDATE 2u /* Replaced by another version via switch_module() */
#define ESPB_STOP_REMOVE 3u /* Removed from Flash/RAM */
#define ESPB_STOP_DEINIT 4u /* Manager shutting down */

/* Well-known optional callback slot ID emitted once when stop begins (arg0 = reason). */
#define ESPB_SLOT_STOP   0xFF00u

/* Keep exported module callbacks/functions visible to llvm_espb CollectExports(). */
#ifndef ESPB_CONTRACT_EXPORT
#  if defined(__GNUC__) || defined(__clang__)
#    define ESPB_CONTRACT_EXPORT __attribute__((used, noinline))
#  else
#    define ESPB_CONTRACT_EXPORT
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Provider contract setup */
int32_t  espb_c_set_version(uint32_t module_id, uint32_t abi_version);
int32_t  espb_c_export_fn(uint32_t module_id, uint32_t method_id, const char *name, const char *export_name);
int32_t  espb_c_add_cb_slot(uint32_t module_id, uint32_t method_id, const char *name);
int32_t  espb_c_is_empty(uint32_t module_id);
uint32_t espb_c_refcount(uint32_t module_id);

/* Consumer bind / unbind (returns handle_id >= 0 on success, negative error otherwise) */
int32_t  espb_c_bind(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, uint32_t method_id);
int32_t  espb_c_bind_name(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, const char *name);
void     espb_c_unbind(int32_t handle_id);

/* Consumer calls (0..3 arguments, scalar/pointer ABI for INTERP/JIT/BOTH/AOT) */
int32_t  espb_c_call_i32(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int32_t *out_i32);
int32_t  espb_c_call_i64(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int64_t *out_i64);
int32_t  espb_c_call_ptr(int32_t handle_id, int32_t argc, uintptr_t a0, uintptr_t a1, uintptr_t a2, int32_t *out_i32);

/* Events / callbacks (returns sub_id >= 0 on success, negative error otherwise) */
int32_t  espb_c_subscribe(uint32_t subscriber_id, uint32_t provider_id, uint32_t slot_method_id, const char *export_name);
void     espb_c_unsubscribe(int32_t sub_id);
int32_t  espb_c_emit_i32(uint32_t provider_id, uint32_t slot_method_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2);

/* Cooperative stop & background worker tracking (lock-free checks, generation-safe tokens). */
int32_t  espb_c_should_stop(uint32_t module_id);
uint32_t espb_c_stop_reason(uint32_t module_id);
int32_t  espb_c_worker_enter(uint32_t module_id);
void     espb_c_worker_leave(int32_t worker_token);
int32_t  espb_c_worker_should_stop(int32_t worker_token);
uint32_t espb_c_worker_stop_reason(int32_t worker_token);

#ifdef __cplusplus
}
#endif

#endif /* ESPB_CONTRACT_API_H */

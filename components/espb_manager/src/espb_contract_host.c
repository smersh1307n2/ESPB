/*
 * espb_contract_host - Bytecode-callable host symbol bridge for espb_contract.
 */
#include "espb_contract_host.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include <string.h>

typedef struct {
    bool in_use;
    uint32_t owner_id;
    EspbContractHandle handle;
} HostHandleSlot;

typedef struct {
    bool in_use;
    uint32_t subscriber_id;
    EspbContractSubHandle sub;
} HostSubSlot;

int32_t  espb_mgr_internal_should_stop(const EspbManager *mgr, uint32_t module_id);
uint32_t espb_mgr_internal_stop_reason(const EspbManager *mgr, uint32_t module_id);
int32_t  espb_mgr_internal_worker_enter(EspbManager *mgr, uint32_t module_id);
void     espb_mgr_internal_worker_leave(EspbManager *mgr, int32_t worker_token);
int32_t  espb_mgr_internal_worker_should_stop(const EspbManager *mgr, int32_t worker_token);
uint32_t espb_mgr_internal_worker_stop_reason(const EspbManager *mgr, int32_t worker_token);

static EspbManager *s_host_mgr = NULL;
static HostHandleSlot s_handles[ESPB_CONTRACT_HOST_MAX_HANDLES];
static HostSubSlot s_subs[ESPB_CONTRACT_HOST_MAX_SUBS];

static void reset_pools(void) {
    memset(s_handles, 0, sizeof(s_handles));
    memset(s_subs, 0, sizeof(s_subs));
}

void espb_contract_host_bind_manager(EspbManager *mgr) {
    if (s_host_mgr != mgr) {
        reset_pools();
        s_host_mgr = mgr;
    }
}

void espb_contract_host_unbind_if_matches(EspbManager *mgr) {
    if (mgr && s_host_mgr == mgr) {
        reset_pools();
        s_host_mgr = NULL;
    }
}

void espb_contract_host_cleanup_owner(EspbManager *mgr, uint32_t owner_id) {
    if (!mgr || s_host_mgr != mgr || owner_id == ESPB_CONTRACT_HOST_ID) {
        return;
    }
    for (int32_t i = 0; i < (int32_t)ESPB_CONTRACT_HOST_MAX_HANDLES; ++i) {
        if (s_handles[i].in_use && s_handles[i].owner_id == owner_id) {
            memset(&s_handles[i], 0, sizeof(s_handles[i]));
        }
    }
    for (int32_t i = 0; i < (int32_t)ESPB_CONTRACT_HOST_MAX_SUBS; ++i) {
        if (s_subs[i].in_use && s_subs[i].subscriber_id == owner_id) {
            memset(&s_subs[i], 0, sizeof(s_subs[i]));
        }
    }
}

EspbManager *espb_contract_host_get_manager(void) {
    return s_host_mgr;
}

static int32_t alloc_handle_slot(uint32_t owner_id, const EspbContractHandle *h) {
    for (int32_t i = 0; i < (int32_t)ESPB_CONTRACT_HOST_MAX_HANDLES; ++i) {
        if (!s_handles[i].in_use) {
            s_handles[i].in_use = true;
            s_handles[i].owner_id = owner_id;
            s_handles[i].handle = *h;
            return i;
        }
    }
    return (int32_t)ESPB_ERR_OUT_OF_MEMORY;
}

static int32_t alloc_sub_slot(uint32_t subscriber_id, const EspbContractSubHandle *s) {
    for (int32_t i = 0; i < (int32_t)ESPB_CONTRACT_HOST_MAX_SUBS; ++i) {
        if (!s_subs[i].in_use) {
            s_subs[i].in_use = true;
            s_subs[i].subscriber_id = subscriber_id;
            s_subs[i].sub = *s;
            return i;
        }
    }
    return (int32_t)ESPB_ERR_OUT_OF_MEMORY;
}

int32_t espb_c_set_version(uint32_t module_id, uint32_t abi_version) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    return (int32_t)espb_mgr_contract_set_version(s_host_mgr, module_id, (uint16_t)abi_version);
}

int32_t espb_c_export_fn(uint32_t module_id, uint32_t method_id, const char *name, const char *export_name) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    return (int32_t)espb_mgr_contract_export_fn(s_host_mgr, module_id, (uint16_t)method_id, name, export_name);
}

int32_t espb_c_add_cb_slot(uint32_t module_id, uint32_t method_id, const char *name) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    return (int32_t)espb_mgr_contract_add_cb_slot(s_host_mgr, module_id, (uint16_t)method_id, name);
}

int32_t espb_c_is_empty(uint32_t module_id) {
    if (!s_host_mgr) {
        return 1;
    }
    return espb_mgr_contract_is_empty(s_host_mgr, module_id) ? 1 : 0;
}

uint32_t espb_c_refcount(uint32_t module_id) {
    if (!s_host_mgr) {
        return 0u;
    }
    return espb_mgr_contract_get_refcount(s_host_mgr, module_id);
}

int32_t espb_c_bind(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, uint32_t method_id) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    EspbContractHandle h;
    EspbResult res = espb_mgr_contract_bind(
        s_host_mgr, owner_id, provider_id, (uint16_t)min_abi, (uint16_t)method_id, &h);
    if (res != ESPB_OK) {
        return (int32_t)res;
    }
    int32_t slot = alloc_handle_slot(owner_id, &h);
    if (slot < 0) {
        espb_mgr_contract_unbind(s_host_mgr, &h);
    }
    return slot;
}

int32_t espb_c_bind_name(uint32_t owner_id, uint32_t provider_id, uint32_t min_abi, const char *name) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    EspbContractHandle h;
    EspbResult res = espb_mgr_contract_bind_by_name(
        s_host_mgr, owner_id, provider_id, (uint16_t)min_abi, name, &h);
    if (res != ESPB_OK) {
        return (int32_t)res;
    }
    int32_t slot = alloc_handle_slot(owner_id, &h);
    if (slot < 0) {
        espb_mgr_contract_unbind(s_host_mgr, &h);
    }
    return slot;
}

void espb_c_unbind(int32_t handle_id) {
    if (!s_host_mgr || handle_id < 0 || handle_id >= (int32_t)ESPB_CONTRACT_HOST_MAX_HANDLES) {
        return;
    }
    if (!s_handles[handle_id].in_use) {
        return;
    }
    espb_mgr_contract_unbind(s_host_mgr, &s_handles[handle_id].handle);
    memset(&s_handles[handle_id], 0, sizeof(s_handles[handle_id]));
}

static int32_t call_i32_args_common(int32_t handle_id,
                                    int32_t argc,
                                    int32_t a0,
                                    int32_t a1,
                                    int32_t a2,
                                    Value *out_val) {
    if (!s_host_mgr || handle_id < 0 || handle_id >= (int32_t)ESPB_CONTRACT_HOST_MAX_HANDLES ||
        !s_handles[handle_id].in_use) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    if (argc < 0 || argc > 3) {
        return (int32_t)ESPB_ERR_INVALID_OPERAND;
    }
    Value args[3] = { ESPB_I32(a0), ESPB_I32(a1), ESPB_I32(a2) };
    return (int32_t)espb_mgr_contract_call(
        s_host_mgr, &s_handles[handle_id].handle, args, (uint32_t)argc, out_val);
}

int32_t espb_c_call_i32(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int32_t *out_i32) {
    Value out;
    memset(&out, 0, sizeof(out));
    int32_t rc = call_i32_args_common(handle_id, argc, a0, a1, a2, out_i32 ? &out : NULL);
    if (rc == (int32_t)ESPB_OK && out_i32) {
        *out_i32 = out.i32;
    }
    return rc;
}

int32_t espb_c_call_i64(int32_t handle_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2, int64_t *out_i64) {
    Value out;
    memset(&out, 0, sizeof(out));
    int32_t rc = call_i32_args_common(handle_id, argc, a0, a1, a2, out_i64 ? &out : NULL);
    if (rc == (int32_t)ESPB_OK && out_i64) {
        *out_i64 = out.i64;
    }
    return rc;
}

int32_t espb_c_call_ptr(int32_t handle_id, int32_t argc, uintptr_t a0, uintptr_t a1, uintptr_t a2, int32_t *out_i32) {
    if (!s_host_mgr || handle_id < 0 || handle_id >= (int32_t)ESPB_CONTRACT_HOST_MAX_HANDLES ||
        !s_handles[handle_id].in_use) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    if (argc < 0 || argc > 3) {
        return (int32_t)ESPB_ERR_INVALID_OPERAND;
    }
    Value args[3] = { ESPB_PTR((void *)a0), ESPB_PTR((void *)a1), ESPB_PTR((void *)a2) };
    Value out;
    memset(&out, 0, sizeof(out));
    int32_t rc = (int32_t)espb_mgr_contract_call(
        s_host_mgr, &s_handles[handle_id].handle, args, (uint32_t)argc, out_i32 ? &out : NULL);
    if (rc == (int32_t)ESPB_OK && out_i32) {
        *out_i32 = out.i32;
    }
    return rc;
}

int32_t espb_c_subscribe(uint32_t subscriber_id, uint32_t provider_id, uint32_t slot_method_id, const char *export_name) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    EspbContractSubHandle s;
    EspbResult res = espb_mgr_contract_subscribe_export(
        s_host_mgr, subscriber_id, provider_id, (uint16_t)slot_method_id, export_name, &s);
    if (res != ESPB_OK) {
        return (int32_t)res;
    }
    int32_t slot = alloc_sub_slot(subscriber_id, &s);
    if (slot < 0) {
        espb_mgr_contract_unsubscribe(s_host_mgr, &s);
    }
    return slot;
}

void espb_c_unsubscribe(int32_t sub_id) {
    if (!s_host_mgr || sub_id < 0 || sub_id >= (int32_t)ESPB_CONTRACT_HOST_MAX_SUBS) {
        return;
    }
    if (!s_subs[sub_id].in_use) {
        return;
    }
    espb_mgr_contract_unsubscribe(s_host_mgr, &s_subs[sub_id].sub);
    memset(&s_subs[sub_id], 0, sizeof(s_subs[sub_id]));
}

int32_t espb_c_emit_i32(uint32_t provider_id, uint32_t slot_method_id, int32_t argc, int32_t a0, int32_t a1, int32_t a2) {
    if (!s_host_mgr) {
        return (int32_t)ESPB_ERR_INVALID_STATE;
    }
    if (argc < 0 || argc > 3) {
        return (int32_t)ESPB_ERR_INVALID_OPERAND;
    }
    Value args[3] = { ESPB_I32(a0), ESPB_I32(a1), ESPB_I32(a2) };
    return (int32_t)espb_mgr_contract_emit(
        s_host_mgr, provider_id, (uint16_t)slot_method_id, args, (uint32_t)argc);
}

int32_t espb_c_should_stop(uint32_t module_id) {
    return espb_mgr_internal_should_stop(s_host_mgr, module_id);
}

uint32_t espb_c_stop_reason(uint32_t module_id) {
    return espb_mgr_internal_stop_reason(s_host_mgr, module_id);
}

int32_t espb_c_worker_enter(uint32_t module_id) {
    return espb_mgr_internal_worker_enter(s_host_mgr, module_id);
}

void espb_c_worker_leave(int32_t worker_token) {
    espb_mgr_internal_worker_leave(s_host_mgr, worker_token);
}

int32_t espb_c_worker_should_stop(int32_t worker_token) {
    return espb_mgr_internal_worker_should_stop(s_host_mgr, worker_token);
}

uint32_t espb_c_worker_stop_reason(int32_t worker_token) {
    return espb_mgr_internal_worker_stop_reason(s_host_mgr, worker_token);
}

static const EspbSymbol s_contract_host_symbols[] = {
    ESP_ELFSYM_EXPORT(espb_c_set_version),
    ESP_ELFSYM_EXPORT(espb_c_export_fn),
    ESP_ELFSYM_EXPORT(espb_c_add_cb_slot),
    ESP_ELFSYM_EXPORT(espb_c_is_empty),
    ESP_ELFSYM_EXPORT(espb_c_refcount),
    ESP_ELFSYM_EXPORT(espb_c_bind),
    ESP_ELFSYM_EXPORT(espb_c_bind_name),
    ESP_ELFSYM_EXPORT(espb_c_unbind),
    ESP_ELFSYM_EXPORT(espb_c_call_i32),
    ESP_ELFSYM_EXPORT(espb_c_call_i64),
    ESP_ELFSYM_EXPORT(espb_c_call_ptr),
    ESP_ELFSYM_EXPORT(espb_c_subscribe),
    ESP_ELFSYM_EXPORT(espb_c_unsubscribe),
    ESP_ELFSYM_EXPORT(espb_c_emit_i32),
    ESP_ELFSYM_EXPORT(espb_c_should_stop),
    ESP_ELFSYM_EXPORT(espb_c_stop_reason),
    ESP_ELFSYM_EXPORT(espb_c_worker_enter),
    ESP_ELFSYM_EXPORT(espb_c_worker_leave),
    ESP_ELFSYM_EXPORT(espb_c_worker_should_stop),
    ESP_ELFSYM_EXPORT(espb_c_worker_stop_reason),
    ESP_ELFSYM_END,
};

const EspbSymbol *espb_contract_host_get_symbols(void) {
    return s_contract_host_symbols;
}

void espb_contract_host_register_symbols(uint8_t module_num) {
    espb_register_symbol_table(module_num, s_contract_host_symbols);
}

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

/*
 * espb_contract - Opt-in module contract & service registry implementation.
 */
#include "espb_manager.h"
#include "espb_contract_host.h"

#if (defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
    (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)

#include "esp_log.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_contract";

typedef struct {
    uint32_t sub_id;
    uint32_t subscriber_id; /* 0 = firmware/host */
    uint8_t  is_export;
    EspbContractNativeFn native_fn;
    void *native_ctx;
    char export_name[ESPB_CONTRACT_EXPORT_LEN];
} EspbContractSubscriber;

typedef struct {
    uint16_t method_id;
    uint8_t  kind;
    uint8_t  reserved;
    char     name[ESPB_CONTRACT_NAME_LEN];
    char     export_name[ESPB_CONTRACT_EXPORT_LEN];
    EspbContractNativeFn native_fn;
    void    *native_ctx;
    EspbContractSubscriber *subs;
    uint16_t sub_count;
    uint16_t sub_capacity;
} EspbContractEntry;

struct EspbContract {
    uint16_t abi_version;
    uint16_t count;
    uint16_t capacity;
    uint16_t reserved;
    uint32_t refcount;
    uint32_t generation;
    EspbContractEntry *entries;
};

typedef struct EspbContractBinding {
    struct EspbContractBinding *next;
    uint32_t owner_id;
    uint32_t provider_id;
    uint32_t generation;
    uint8_t  provider_slot;
} EspbContractBinding;

/* Internal manager hooks implemented in espb_manager.c */
void espb_mgr_internal_lock(EspbManager *mgr);
void espb_mgr_internal_unlock(EspbManager *mgr);
EspbMgrActiveSlot *espb_mgr_internal_find_slot(EspbManager *mgr, uint32_t module_id, uint8_t *out_idx);
EspbResult espb_mgr_internal_call_export_locked(EspbMgrActiveSlot *slot,
                                                const char *func_name,
                                                const Value *args,
                                                uint32_t num_args,
                                                Value *out_result);

static void copy_cstr(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= dst_cap) {
        len = dst_cap - 1u;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static EspbContract *ensure_contract_locked(EspbManager *mgr, EspbMgrActiveSlot *slot) {
    if (slot->contract) {
        return slot->contract;
    }
    EspbContract *c = (EspbContract *)calloc(1u, sizeof(EspbContract));
    if (!c) {
        return NULL;
    }
    c->abi_version = ESPB_CONTRACT_DEFAULT_VERSION;
    c->generation = ++mgr->contract_gen_seq;
    if (c->generation == 0u) {
        c->generation = ++mgr->contract_gen_seq;
    }
    slot->contract = c;
    return c;
}

static int32_t find_entry_by_id(const EspbContract *c, uint16_t method_id) {
    if (!c) {
        return -1;
    }
    for (uint16_t i = 0u; i < c->count; ++i) {
        if (c->entries[i].method_id == method_id) {
            return (int32_t)i;
        }
    }
    return -1;
}

static int32_t find_entry_by_name(const EspbContract *c, const char *name) {
    if (!c || !name || !name[0]) {
        return -1;
    }
    for (uint16_t i = 0u; i < c->count; ++i) {
        if (c->entries[i].name[0] != '\0' && strcmp(c->entries[i].name, name) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static EspbResult ensure_entry_capacity(EspbContract *c, uint16_t needed) {
    if (needed <= c->capacity) {
        return ESPB_OK;
    }
    uint16_t new_cap = (c->capacity == 0u) ? 4u : (uint16_t)(c->capacity * 2u);
    if (new_cap < needed) {
        new_cap = needed;
    }
    EspbContractEntry *new_arr = (EspbContractEntry *)realloc(
        c->entries, (size_t)new_cap * sizeof(EspbContractEntry));
    if (!new_arr) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memset(new_arr + c->capacity, 0,
           (size_t)(new_cap - c->capacity) * sizeof(EspbContractEntry));
    c->entries = new_arr;
    c->capacity = new_cap;
    return ESPB_OK;
}

static EspbResult upsert_entry_locked(EspbManager *mgr,
                                      uint32_t module_id,
                                      const EspbContractDesc *desc) {
    if (!mgr || !mgr->initialized || !desc) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (desc->kind == ESPB_CONTRACT_KIND_EXPORT_FN && (!desc->export_name || !desc->export_name[0])) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (desc->kind == ESPB_CONTRACT_KIND_NATIVE_FN && !desc->native_fn) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (desc->kind != ESPB_CONTRACT_KIND_EXPORT_FN &&
        desc->kind != ESPB_CONTRACT_KIND_NATIVE_FN &&
        desc->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    if (!slot) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbContract *c = ensure_contract_locked(mgr, slot);
    if (!c) {
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    int32_t idx = find_entry_by_id(c, desc->method_id);
    if (idx >= 0) {
        EspbContractEntry *e = &c->entries[idx];
        if (e->kind == ESPB_CONTRACT_KIND_CALLBACK_SLOT &&
            desc->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT &&
            e->sub_count > 0u) {
            return ESPB_ERR_INVALID_STATE;
        }
        e->kind = desc->kind;
        copy_cstr(e->name, sizeof(e->name), desc->name);
        copy_cstr(e->export_name, sizeof(e->export_name), desc->export_name);
        e->native_fn = desc->native_fn;
        e->native_ctx = desc->native_ctx;
        return ESPB_OK;
    }

    EspbResult er = ensure_entry_capacity(c, (uint16_t)(c->count + 1u));
    if (er != ESPB_OK) {
        return er;
    }
    EspbContractEntry *e = &c->entries[c->count++];
    memset(e, 0, sizeof(*e));
    e->method_id = desc->method_id;
    e->kind = desc->kind;
    copy_cstr(e->name, sizeof(e->name), desc->name);
    copy_cstr(e->export_name, sizeof(e->export_name), desc->export_name);
    e->native_fn = desc->native_fn;
    e->native_ctx = desc->native_ctx;
    return ESPB_OK;
}

static void track_binding_locked(EspbManager *mgr,
                                 uint32_t owner_id,
                                 uint32_t provider_id,
                                 uint32_t generation,
                                 uint8_t provider_slot) {
    if (owner_id == ESPB_CONTRACT_HOST_ID) {
        return;
    }
    EspbMgrActiveSlot *owner_slot = espb_mgr_internal_find_slot(mgr, owner_id, NULL);
    if (!owner_slot) {
        return;
    }
    EspbContractBinding *node = (EspbContractBinding *)malloc(sizeof(EspbContractBinding));
    if (!node) {
        return;
    }
    node->owner_id = owner_id;
    node->provider_id = provider_id;
    node->generation = generation;
    node->provider_slot = provider_slot;
    node->next = (EspbContractBinding *)owner_slot->contract_bindings;
    owner_slot->contract_bindings = node;
}

static void untrack_binding_locked(EspbManager *mgr,
                                   uint32_t owner_id,
                                   uint32_t provider_id,
                                   uint32_t generation) {
    if (owner_id == ESPB_CONTRACT_HOST_ID) {
        return;
    }
    EspbMgrActiveSlot *owner_slot = espb_mgr_internal_find_slot(mgr, owner_id, NULL);
    if (!owner_slot) {
        return;
    }
    EspbContractBinding **pp = (EspbContractBinding **)&owner_slot->contract_bindings;
    while (*pp) {
        EspbContractBinding *cur = *pp;
        if (cur->provider_id == provider_id && cur->generation == generation) {
            *pp = cur->next;
            free(cur);
            return;
        }
        pp = &cur->next;
    }
}

uint32_t espb_contract_internal_refcount(const EspbContract *c) {
    return c ? c->refcount : 0u;
}

static void append_unique_id(uint32_t *out_ids, uint32_t *io_count, uint32_t max_ids, uint32_t id) {
    if (!out_ids || !io_count || id == 0u || id == ESPB_CONTRACT_HOST_ID) {
        return;
    }
    for (uint32_t i = 0u; i < *io_count; ++i) {
        if (out_ids[i] == id) {
            return;
        }
    }
    if (*io_count < max_ids) {
        out_ids[(*io_count)++] = id;
    }
}

uint32_t espb_contract_internal_list_dependents_locked(EspbManager *mgr,
                                                      uint32_t provider_id,
                                                      uint32_t *out_ids,
                                                      uint32_t max_ids) {
    if (!mgr || !out_ids || max_ids == 0u || provider_id == 0u) {
        return 0u;
    }
    uint32_t count = 0u;

    /* 1. Consumers holding live method bindings to provider_id. */
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *cs = &mgr->slots[i];
        if (!cs->in_use || cs->module_id == provider_id) {
            continue;
        }
        const EspbContractBinding *b = (const EspbContractBinding *)cs->contract_bindings;
        while (b) {
            if (b->provider_id == provider_id) {
                append_unique_id(out_ids, &count, max_ids, cs->module_id);
                break;
            }
            b = b->next;
        }
    }

    /* 2. Module subscribers registered on provider_id's callback slots. */
    EspbMgrActiveSlot *ps = espb_mgr_internal_find_slot(mgr, provider_id, NULL);
    if (ps && ps->contract) {
        const EspbContract *c = ps->contract;
        for (uint16_t ei = 0u; ei < c->count; ++ei) {
            const EspbContractEntry *e = &c->entries[ei];
            if (e->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT) {
                continue;
            }
            for (uint16_t si = 0u; si < e->sub_count; ++si) {
                const uint32_t sub_mod = e->subs[si].subscriber_id;
                if (sub_mod != 0u && sub_mod != provider_id &&
                    espb_mgr_internal_find_slot(mgr, sub_mod, NULL) != NULL) {
                    append_unique_id(out_ids, &count, max_ids, sub_mod);
                }
            }
        }
    }
    return count;
}

uint32_t espb_contract_internal_list_providers_locked(EspbManager *mgr,
                                                     uint32_t consumer_id,
                                                     uint32_t *out_ids,
                                                     uint32_t max_ids) {
    if (!mgr || !out_ids || max_ids == 0u || consumer_id == 0u) {
        return 0u;
    }
    uint32_t count = 0u;

    /* 1. Providers bound via live contract method bindings held by consumer_id. */
    EspbMgrActiveSlot *cs = espb_mgr_internal_find_slot(mgr, consumer_id, NULL);
    if (cs) {
        const EspbContractBinding *b = (const EspbContractBinding *)cs->contract_bindings;
        while (b) {
            if (b->provider_id != 0u && b->provider_id != consumer_id &&
                espb_mgr_internal_find_slot(mgr, b->provider_id, NULL) != NULL) {
                append_unique_id(out_ids, &count, max_ids, b->provider_id);
            }
            b = b->next;
        }
    }

    /* 2. Active providers whose callback slots have consumer_id subscribed. */
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        const EspbMgrActiveSlot *ps = &mgr->slots[i];
        if (!ps->in_use || ps->module_id == consumer_id || !ps->contract) {
            continue;
        }
        const EspbContract *c = ps->contract;
        for (uint16_t ei = 0u; ei < c->count; ++ei) {
            const EspbContractEntry *e = &c->entries[ei];
            if (e->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT) {
                continue;
            }
            for (uint16_t si = 0u; si < e->sub_count; ++si) {
                if (e->subs[si].subscriber_id == consumer_id) {
                    append_unique_id(out_ids, &count, max_ids, ps->module_id);
                    break;
                }
            }
        }
    }
    return count;
}

void espb_contract_internal_free(EspbContract *c) {
    if (!c) {
        return;
    }
    for (uint16_t i = 0u; i < c->count; ++i) {
        if (c->entries[i].subs) {
            free(c->entries[i].subs);
            c->entries[i].subs = NULL;
        }
    }
    free(c->entries);
    free(c);
}

static bool sub_counts_as_ref(uint32_t subscriber_id, uint32_t provider_id, uint16_t slot_method_id) {
    /* Stop-signal hooks and self-subscriptions must never block stop/update/remove. */
    if (slot_method_id == ESPB_CONTRACT_SLOT_STOP || subscriber_id == provider_id) {
        return false;
    }
    return true;
}

/* Releases all outbound bindings and callback subscriptions owned by module_id. */
void espb_contract_internal_cleanup_consumer_locked(EspbManager *mgr, EspbMgrActiveSlot *consumer_slot) {
    if (!mgr || !consumer_slot) {
        return;
    }
    const uint32_t consumer_id = consumer_slot->module_id;

    /* 1. Release tracked method bindings held by this consumer. */
    EspbContractBinding *b = (EspbContractBinding *)consumer_slot->contract_bindings;
    consumer_slot->contract_bindings = NULL;
    while (b) {
        EspbContractBinding *next = b->next;
        if (b->provider_slot < ESPB_MGR_MAX_ACTIVE_SLOTS) {
            EspbMgrActiveSlot *ps = &mgr->slots[b->provider_slot];
            if (ps->in_use && ps->module_id == b->provider_id &&
                ps->contract && ps->contract->generation == b->generation &&
                ps->contract->refcount > 0u) {
                ps->contract->refcount--;
            }
        }
        free(b);
        b = next;
    }

    /* 2. Remove all callback subscriptions owned by this consumer across all providers. */
    for (uint32_t i = 0u; i < ESPB_MGR_MAX_ACTIVE_SLOTS; ++i) {
        EspbMgrActiveSlot *ps = &mgr->slots[i];
        if (!ps->in_use || !ps->contract) {
            continue;
        }
        EspbContract *c = ps->contract;
        for (uint16_t ei = 0u; ei < c->count; ++ei) {
            EspbContractEntry *e = &c->entries[ei];
            if (e->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT || e->sub_count == 0u) {
                continue;
            }
            uint16_t w = 0u;
            for (uint16_t r = 0u; r < e->sub_count; ++r) {
                if (e->subs[r].subscriber_id == consumer_id) {
                    if (sub_counts_as_ref(consumer_id, ps->module_id, e->method_id) &&
                        c->refcount > 0u) {
                        c->refcount--;
                    }
                } else {
                    if (w != r) {
                        e->subs[w] = e->subs[r];
                    }
                    w++;
                }
            }
            e->sub_count = w;
        }
    }
    espb_contract_host_cleanup_owner(mgr, consumer_id);
}

bool espb_mgr_contract_is_empty(EspbManager *mgr, uint32_t module_id) {
    return espb_mgr_contract_get_count(mgr, module_id) == 0u;
}

uint32_t espb_mgr_contract_get_count(EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized) {
        return 0u;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    const uint32_t cnt = (slot && slot->contract) ? (uint32_t)slot->contract->count : 0u;
    espb_mgr_internal_unlock(mgr);
    return cnt;
}

uint32_t espb_mgr_contract_get_refcount(EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized) {
        return 0u;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    const uint32_t rc = (slot && slot->contract) ? slot->contract->refcount : 0u;
    espb_mgr_internal_unlock(mgr);
    return rc;
}

uint16_t espb_mgr_contract_get_abi_version(EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized) {
        return 0u;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    const uint16_t ver = (slot && slot->contract) ? slot->contract->abi_version : 0u;
    espb_mgr_internal_unlock(mgr);
    return ver;
}

EspbResult espb_mgr_contract_set_version(EspbManager *mgr,
                                         uint32_t module_id,
                                         uint16_t abi_version) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    if (!slot) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbContract *c = ensure_contract_locked(mgr, slot);
    if (!c) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    c->abi_version = abi_version;
    espb_mgr_internal_unlock(mgr);
    return ESPB_OK;
}

EspbResult espb_mgr_contract_export_fn(EspbManager *mgr,
                                       uint32_t module_id,
                                       uint16_t method_id,
                                       const char *name,
                                       const char *export_name) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    const EspbContractDesc d = ESPB_CONTRACT_EXPORT_FN(method_id, name, export_name);
    espb_mgr_internal_lock(mgr);
    const EspbResult res = upsert_entry_locked(mgr, module_id, &d);
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_export_native(EspbManager *mgr,
                                           uint32_t module_id,
                                           uint16_t method_id,
                                           const char *name,
                                           EspbContractNativeFn fn,
                                           void *ctx) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    const EspbContractDesc d = ESPB_CONTRACT_NATIVE_FN(method_id, name, fn, ctx);
    espb_mgr_internal_lock(mgr);
    const EspbResult res = upsert_entry_locked(mgr, module_id, &d);
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_add_cb_slot(EspbManager *mgr,
                                         uint32_t module_id,
                                         uint16_t method_id,
                                         const char *name) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    const EspbContractDesc d = ESPB_CONTRACT_CB_SLOT(method_id, name);
    espb_mgr_internal_lock(mgr);
    const EspbResult res = upsert_entry_locked(mgr, module_id, &d);
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_register_table(EspbManager *mgr,
                                            uint32_t module_id,
                                            uint16_t abi_version,
                                            const EspbContractDesc *descs,
                                            uint32_t count) {
    if (!mgr || !mgr->initialized || (count > 0u && !descs)) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (count == 0u) {
        return ESPB_OK; /* Opt-in empty table allocates nothing. */
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    if (!slot) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbContract *c = ensure_contract_locked(mgr, slot);
    if (!c) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    c->abi_version = abi_version;
    EspbResult res = ensure_entry_capacity(c, (uint16_t)(c->count + count));
    for (uint32_t i = 0u; res == ESPB_OK && i < count; ++i) {
        res = upsert_entry_locked(mgr, module_id, &descs[i]);
    }
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_clear(EspbManager *mgr, uint32_t module_id) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *slot = espb_mgr_internal_find_slot(mgr, module_id, NULL);
    if (!slot) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    if (!slot->contract) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_OK;
    }
    if (slot->contract->refcount > 0u) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }
    espb_contract_internal_free(slot->contract);
    slot->contract = NULL;
    espb_mgr_internal_unlock(mgr);
    return ESPB_OK;
}

static EspbResult bind_internal_locked(EspbManager *mgr,
                                       uint32_t owner_id,
                                       uint32_t provider_id,
                                       uint16_t min_abi_version,
                                       bool by_name,
                                       uint16_t method_id,
                                       const char *name,
                                       EspbContractHandle *out_handle) {
    if (!out_handle) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_handle, 0, sizeof(*out_handle));

    uint8_t slot_idx = 0u;
    EspbMgrActiveSlot *ps = espb_mgr_internal_find_slot(mgr, provider_id, &slot_idx);
    if (!ps || !ps->contract) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbContract *c = ps->contract;
    if (c->abi_version < min_abi_version) {
        return ESPB_ERR_INVALID_STATE;
    }
    const int32_t ei = by_name ? find_entry_by_name(c, name) : find_entry_by_id(c, method_id);
    if (ei < 0) {
        return ESPB_ERR_INVALID_FUNC_INDEX;
    }
    const EspbContractEntry *e = &c->entries[ei];
    if (e->kind != ESPB_CONTRACT_KIND_EXPORT_FN && e->kind != ESPB_CONTRACT_KIND_NATIVE_FN) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    c->refcount++;
    track_binding_locked(mgr, owner_id, provider_id, c->generation, slot_idx);

    out_handle->provider_id = provider_id;
    out_handle->owner_id = owner_id;
    out_handle->generation = c->generation;
    out_handle->method_id = e->method_id;
    out_handle->entry_index = (uint16_t)ei;
    out_handle->slot_index = slot_idx;
    out_handle->valid = 1u;
    return ESPB_OK;
}

EspbResult espb_mgr_contract_bind(EspbManager *mgr,
                                  uint32_t owner_id,
                                  uint32_t provider_id,
                                  uint16_t min_abi_version,
                                  uint16_t method_id,
                                  EspbContractHandle *out_handle) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    const EspbResult res = bind_internal_locked(
        mgr, owner_id, provider_id, min_abi_version, false, method_id, NULL, out_handle);
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_bind_by_name(EspbManager *mgr,
                                          uint32_t owner_id,
                                          uint32_t provider_id,
                                          uint16_t min_abi_version,
                                          const char *name,
                                          EspbContractHandle *out_handle) {
    if (!mgr || !mgr->initialized || !name || !name[0]) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    espb_mgr_internal_lock(mgr);
    const EspbResult res = bind_internal_locked(
        mgr, owner_id, provider_id, min_abi_version, true, 0u, name, out_handle);
    espb_mgr_internal_unlock(mgr);
    return res;
}

void espb_mgr_contract_unbind(EspbManager *mgr, EspbContractHandle *handle) {
    if (!mgr || !mgr->initialized || !handle || !handle->valid) {
        return;
    }
    espb_mgr_internal_lock(mgr);
    if (handle->slot_index < ESPB_MGR_MAX_ACTIVE_SLOTS) {
        EspbMgrActiveSlot *ps = &mgr->slots[handle->slot_index];
        if (ps->in_use && ps->module_id == handle->provider_id &&
            ps->contract && ps->contract->generation == handle->generation &&
            ps->contract->refcount > 0u) {
            ps->contract->refcount--;
        }
    }
    untrack_binding_locked(mgr, handle->owner_id, handle->provider_id, handle->generation);
    memset(handle, 0, sizeof(*handle));
    espb_mgr_internal_unlock(mgr);
}

EspbResult espb_mgr_contract_call(EspbManager *mgr,
                                  const EspbContractHandle *handle,
                                  const Value *args,
                                  uint32_t num_args,
                                  Value *out_result) {
    if (!mgr || !mgr->initialized || !handle || !handle->valid) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    if (handle->slot_index >= ESPB_MGR_MAX_ACTIVE_SLOTS) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }
    EspbMgrActiveSlot *ps = &mgr->slots[handle->slot_index];
    if (!ps->in_use || ps->module_id != handle->provider_id ||
        !ps->contract || ps->contract->generation != handle->generation ||
        handle->entry_index >= ps->contract->count) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_INVALID_STATE;
    }

    const EspbContractEntry *e = &ps->contract->entries[handle->entry_index];
    EspbResult res = ESPB_ERR_INVALID_OPERAND;
    if (e->kind == ESPB_CONTRACT_KIND_NATIVE_FN && e->native_fn) {
        res = e->native_fn(e->native_ctx, args, num_args, out_result);
    } else if (e->kind == ESPB_CONTRACT_KIND_EXPORT_FN) {
        res = espb_mgr_internal_call_export_locked(ps, e->export_name, args, num_args, out_result);
    }
    espb_mgr_internal_unlock(mgr);
    return res;
}

static EspbResult add_subscriber_locked(EspbManager *mgr,
                                        uint32_t subscriber_id,
                                        uint32_t provider_id,
                                        uint16_t slot_method_id,
                                        uint8_t is_export,
                                        EspbContractNativeFn fn,
                                        void *ctx,
                                        const char *export_name,
                                        EspbContractSubHandle *out_sub) {
    if (!out_sub) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(out_sub, 0, sizeof(*out_sub));

    if (is_export) {
        if (subscriber_id == ESPB_CONTRACT_HOST_ID || !export_name || !export_name[0]) {
            return ESPB_ERR_INVALID_OPERAND;
        }
        if (!espb_mgr_internal_find_slot(mgr, subscriber_id, NULL)) {
            return ESPB_ERR_SECTION_NOT_FOUND;
        }
    } else if (!fn) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    uint8_t slot_idx = 0u;
    EspbMgrActiveSlot *ps = espb_mgr_internal_find_slot(mgr, provider_id, &slot_idx);
    if (!ps || !ps->contract) {
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    EspbContract *c = ps->contract;
    const int32_t ei = find_entry_by_id(c, slot_method_id);
    if (ei < 0) {
        return ESPB_ERR_INVALID_FUNC_INDEX;
    }
    EspbContractEntry *e = &c->entries[ei];
    if (e->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    if (e->sub_count >= e->sub_capacity) {
        uint16_t new_cap = (e->sub_capacity == 0u) ? 2u : (uint16_t)(e->sub_capacity * 2u);
        EspbContractSubscriber *new_arr = (EspbContractSubscriber *)realloc(
            e->subs, (size_t)new_cap * sizeof(EspbContractSubscriber));
        if (!new_arr) {
            return ESPB_ERR_OUT_OF_MEMORY;
        }
        e->subs = new_arr;
        e->sub_capacity = new_cap;
    }

    EspbContractSubscriber *s = &e->subs[e->sub_count++];
    memset(s, 0, sizeof(*s));
    s->sub_id = ++mgr->contract_sub_seq;
    if (s->sub_id == 0u) {
        s->sub_id = ++mgr->contract_sub_seq;
    }
    s->subscriber_id = subscriber_id;
    s->is_export = is_export;
    s->native_fn = fn;
    s->native_ctx = ctx;
    copy_cstr(s->export_name, sizeof(s->export_name), export_name);
    if (sub_counts_as_ref(subscriber_id, provider_id, slot_method_id)) {
        c->refcount++;
    }

    out_sub->provider_id = provider_id;
    out_sub->subscriber_id = subscriber_id;
    out_sub->generation = c->generation;
    out_sub->sub_id = s->sub_id;
    out_sub->slot_method_id = slot_method_id;
    out_sub->entry_index = (uint16_t)ei;
    out_sub->provider_slot = slot_idx;
    out_sub->valid = 1u;
    return ESPB_OK;
}

EspbResult espb_mgr_contract_subscribe_native(EspbManager *mgr,
                                              uint32_t subscriber_id,
                                              uint32_t provider_id,
                                              uint16_t slot_method_id,
                                              EspbContractNativeFn fn,
                                              void *ctx,
                                              EspbContractSubHandle *out_sub) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    const EspbResult res = add_subscriber_locked(
        mgr, subscriber_id, provider_id, slot_method_id, 0u, fn, ctx, NULL, out_sub);
    espb_mgr_internal_unlock(mgr);
    return res;
}

EspbResult espb_mgr_contract_subscribe_export(EspbManager *mgr,
                                              uint32_t subscriber_id,
                                              uint32_t provider_id,
                                              uint16_t slot_method_id,
                                              const char *export_name,
                                              EspbContractSubHandle *out_sub) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    const EspbResult res = add_subscriber_locked(
        mgr, subscriber_id, provider_id, slot_method_id, 1u, NULL, NULL, export_name, out_sub);
    espb_mgr_internal_unlock(mgr);
    return res;
}

void espb_mgr_contract_unsubscribe(EspbManager *mgr, EspbContractSubHandle *sub) {
    if (!mgr || !mgr->initialized || !sub || !sub->valid) {
        return;
    }
    espb_mgr_internal_lock(mgr);
    if (sub->provider_slot < ESPB_MGR_MAX_ACTIVE_SLOTS) {
        EspbMgrActiveSlot *ps = &mgr->slots[sub->provider_slot];
        if (ps->in_use && ps->module_id == sub->provider_id &&
            ps->contract && ps->contract->generation == sub->generation &&
            sub->entry_index < ps->contract->count) {
            EspbContractEntry *e = &ps->contract->entries[sub->entry_index];
            for (uint16_t i = 0u; i < e->sub_count; ++i) {
                if (e->subs[i].sub_id == sub->sub_id) {
                    if (i + 1u < e->sub_count) {
                        memmove(&e->subs[i], &e->subs[i + 1u],
                                (size_t)(e->sub_count - i - 1u) * sizeof(EspbContractSubscriber));
                    }
                    e->sub_count--;
                    if (sub_counts_as_ref(sub->subscriber_id, sub->provider_id, sub->slot_method_id) &&
                        ps->contract->refcount > 0u) {
                        ps->contract->refcount--;
                    }
                    break;
                }
            }
        }
    }
    memset(sub, 0, sizeof(*sub));
    espb_mgr_internal_unlock(mgr);
}

EspbResult espb_mgr_contract_emit(EspbManager *mgr,
                                  uint32_t provider_id,
                                  uint16_t slot_method_id,
                                  const Value *args,
                                  uint32_t num_args) {
    if (!mgr || !mgr->initialized) {
        return ESPB_ERR_INVALID_STATE;
    }
    espb_mgr_internal_lock(mgr);
    EspbMgrActiveSlot *ps = espb_mgr_internal_find_slot(mgr, provider_id, NULL);
    if (!ps || !ps->contract) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_SECTION_NOT_FOUND;
    }
    const int32_t ei = find_entry_by_id(ps->contract, slot_method_id);
    if (ei < 0) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_INVALID_FUNC_INDEX;
    }
    EspbContractEntry *e = &ps->contract->entries[ei];
    if (e->kind != ESPB_CONTRACT_KIND_CALLBACK_SLOT) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (e->sub_count == 0u) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_OK;
    }

    /* Snapshot subscribers so callbacks may safely subscribe/unsubscribe during emit. */
    const uint16_t snap_count = e->sub_count;
    EspbContractSubscriber *snap = (EspbContractSubscriber *)malloc(
        (size_t)snap_count * sizeof(EspbContractSubscriber));
    if (!snap) {
        espb_mgr_internal_unlock(mgr);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memcpy(snap, e->subs, (size_t)snap_count * sizeof(EspbContractSubscriber));

    EspbResult first_err = ESPB_OK;
    for (uint16_t i = 0u; i < snap_count; ++i) {
        EspbResult r = ESPB_OK;
        if (!snap[i].is_export && snap[i].native_fn) {
            r = snap[i].native_fn(snap[i].native_ctx, args, num_args, NULL);
        } else if (snap[i].is_export) {
            EspbMgrActiveSlot *sub_slot = espb_mgr_internal_find_slot(mgr, snap[i].subscriber_id, NULL);
            if (sub_slot) {
                r = espb_mgr_internal_call_export_locked(
                    sub_slot, snap[i].export_name, args, num_args, NULL);
            }
        }
        if (r != ESPB_OK && first_err == ESPB_OK) {
            first_err = r;
            ESP_LOGW(TAG, "Callback emit err=%d provider=0x%08lx slot=%u sub=0x%08lx",
                     (int)r, (unsigned long)provider_id, (unsigned)slot_method_id,
                     (unsigned long)snap[i].subscriber_id);
        }
    }
    free(snap);
    espb_mgr_internal_unlock(mgr);
    return first_err;
}

#endif /* CONFIG_ESPB_ENABLE_BLOB_STORE || CONFIG_ESPB_ENABLE_AOT */

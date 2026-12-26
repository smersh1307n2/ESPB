#include "espb_manager.h"
#include "espb_mgr_ctl.h"
#include "espb_contract_host.h"
#include "espb_host_symbols.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t g_fake_free_heap = 262144u;

/* ---- Fake Flash partition ---- */
static uint8_t s_src_mem[128u * 1024u];
static esp_partition_t s_src_part = { "espb_src", 0x2D0000u, sizeof(s_src_mem), s_src_mem };

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label) {
    (void)type; (void)subtype;
    if (label && strcmp(label, "espb_src") == 0) return &s_src_part;
    return NULL;
}
esp_err_t esp_partition_read(const esp_partition_t *part, size_t off, void *dst, size_t sz) {
    if (!part || off + sz > part->size) return ESP_ERR_INVALID_SIZE;
    memcpy(dst, part->storage + off, sz);
    return ESP_OK;
}
esp_err_t esp_partition_write(const esp_partition_t *part, size_t off, const void *src, size_t sz) {
    if (!part || off + sz > part->size) return ESP_ERR_INVALID_SIZE;
    for (size_t i = 0; i < sz; ++i) part->storage[off + i] &= ((const uint8_t *)src)[i];
    return ESP_OK;
}
static uint32_t s_pool_erase_count = 0u;
esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t off, size_t sz) {
    if (!part || off + sz > part->size) return ESP_ERR_INVALID_SIZE;
    if (off >= ESPB_BLOB_OFF_POOL) {
        s_pool_erase_count++;
    }
    memset(part->storage + off, 0xFF, sz);
    return ESP_OK;
}
esp_err_t esp_partition_mmap(const esp_partition_t *part, size_t off, size_t sz,
                             esp_partition_mmap_memory_t mem, const void **out_ptr,
                             esp_partition_mmap_handle_t *out_handle) {
    (void)mem;
    if (!part || off + sz > part->size) return ESP_ERR_INVALID_SIZE;
    *out_ptr = part->storage + off;
    *out_handle = (esp_partition_mmap_handle_t)(off + 1u);
    return ESP_OK;
}
void esp_partition_munmap(esp_partition_mmap_handle_t handle) { (void)handle; }

/* ---- Minimal ESPB interpreter/runtime shims with fault injection ---- */
static uint32_t s_fail_load_id = 0u;
static uint32_t s_fail_load_count = 0u;
static uint32_t s_fail_load_after_id = 0u;
static uint32_t s_run_count[16];

static void make_fake_espb(uint8_t *buf, size_t sz, uint32_t mod_id) {
    memset(buf, 0, sz);
    buf[0] = 'E'; buf[1] = 'S'; buf[2] = 'P'; buf[3] = 'B';
    memcpy(buf + 4, &mod_id, 4);
}

EspbResult espb_parse_module(EspbModule **out_module, const uint8_t *data, size_t size) {
    if (!out_module || !data || size < 8u) return ESPB_ERR_INVALID_MAGIC;
    uint32_t id = 0u;
    memcpy(&id, data + 4, 4);
    if (s_fail_load_id == id && s_fail_load_count > 0u) {
        s_fail_load_count--;
        return ESPB_ERR_VALIDATION_FAILED;
    }
    if (s_fail_load_after_id == id) {
        return ESPB_ERR_VALIDATION_FAILED;
    }
    EspbModule *m = (EspbModule *)calloc(1u, sizeof(EspbModule));
    if (!m) return ESPB_ERR_OUT_OF_MEMORY;
    m->num_exports = 1u;
    m->exports = (EspbExportDesc *)calloc(1u, sizeof(EspbExportDesc));
    m->exports[0].name = (char *)malloc(5u);
    strcpy(m->exports[0].name, "main");
    m->exports[0].kind = 0u;
    m->num_functions = 1u;
    m->exports[0].index = 0u;
    m->exports[0].kind = ESPB_IMPORT_KIND_FUNC;
    (void)id;
    *out_module = m;
    return ESPB_OK;
}
void espb_free_module(EspbModule *module) {
    if (!module) return;
    if (module->exports) {
        free(module->exports[0].name);
        free(module->exports);
    }
    free(module);
}
EspbResult espb_instantiate(EspbInstance **out_inst, const EspbModule *module) {
    if (!out_inst || !module) return ESPB_ERR_INVALID_OPERAND;
    EspbInstance *inst = (EspbInstance *)calloc(1u, sizeof(EspbInstance));
    if (!inst) return ESPB_ERR_OUT_OF_MEMORY;
    inst->module = (EspbModule *)module;
    *out_inst = inst;
    return ESPB_OK;
}
void espb_free_instance(EspbInstance *inst) { free(inst); }
ExecutionContext *create_execution_context(EspbInstance *inst) {
    (void)inst;
    return (ExecutionContext *)calloc(1u, sizeof(ExecutionContext));
}
void free_execution_context(ExecutionContext *ctx) { free(ctx); }
ExecutionContext *init_execution_context(void) {
    return (ExecutionContext *)calloc(1u, sizeof(ExecutionContext));
}
EspbResult espb_call_function(EspbInstance *inst, ExecutionContext *ctx,
                              uint32_t func_idx, const Value *args, Value *results) {
    (void)ctx; (void)args;
    if (!inst) return ESPB_ERR_INVALID_STATE;
    if (func_idx < 16u) s_run_count[func_idx]++;
    if (results) results[0].u64 = (uint64_t)func_idx * 10u;
    return ESPB_OK;
}

EspbResult espb_execute_function(EspbInstance *inst, ExecutionContext *ctx,
                                 uint32_t func_index, const Value *args, Value *results) {
    (void)ctx; (void)args;
    if (!inst) return ESPB_ERR_INVALID_STATE;
    if (func_index < 16u) s_run_count[func_index]++;
    if (results) results[0].u64 = (uint64_t)func_index * 10u;
    return ESPB_OK;
}
void espb_register_symbol_table(uint8_t mod_num, const EspbSymbol *symbols) {
    (void)mod_num; (void)symbols;
}
void espb_register_symbol_table_ex(uint8_t mod_num, const EspbSymbol *symbols, bool allow_fallback) {
    (void)mod_num; (void)symbols; (void)allow_fallback;
}

bool espb_try_call_jit_compiled(EspbInstance *inst, uint32_t func_index,
                                const Value *args, Value *results, EspbResult *out_res) {
    (void)inst; (void)func_index; (void)args; (void)results; (void)out_res;
    return false;
}

static EspbResult dummy_native_fn(void *ctx, const Value *args, uint32_t argc, Value *out) {
    (void)ctx; (void)args; (void)argc;
    if (out) out->u32 = 123u;
    return ESPB_OK;
}

/* ---- Helpers ---- */
static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_and_upsert(EspbManager *mgr, uint32_t id, uint16_t order,
                             uint32_t dep0, const char *entry) {
    uint8_t blob[64];
    make_fake_espb(blob, sizeof(blob), id);
    uint32_t crc = espb_blob_calc_bytes_crc32(blob, sizeof(blob));
    EspbMgrUpload up;
    assert(espb_mgr_upload_begin(mgr, &up, id, 1u, sizeof(blob), 0u) == ESPB_OK);
    assert(espb_mgr_upload_chunk(mgr, &up, blob, sizeof(blob)) == ESPB_OK);
    assert(espb_mgr_upload_commit(mgr, &up, crc, NULL) == ESPB_OK);
    EspbMgrManifestEntry me;
    memset(&me, 0, sizeof(me));
    me.module_id = id;
    me.module_version = 1u;
    me.source_crc32 = crc;
    me.order = order;
    me.role = ESPB_MGR_ROLE_RESIDENT;
    me.exec_policy = ESPB_MGR_EXEC_INTERP;
    me.source_mode = ESPB_MGR_SRC_RAM_COPY;
    me.flags = ESPB_MGR_FLAG_ENABLED;
    me.depends_on[0] = dep0;
    strncpy(me.entry_name, entry, sizeof(me.entry_name) - 1u);
    assert(espb_mgr_upsert_entry(mgr, &me) == ESPB_OK);
}

static bool is_active(EspbManager *mgr, uint32_t id) {
    EspbMgrModuleStatus items[32];
    uint32_t n = 0u;
    assert(espb_mgr_list_modules(mgr, items, 32u, &n) == ESPB_OK);
    for (uint32_t i = 0u; i < n; ++i) {
        if (items[i].module_id == id) return items[i].active_kind != 0u;
    }
    return false;
}

/* ---- Fake transport capture & auth recorder ---- */
typedef struct {
    uint8_t last_status;
    uint8_t last_payload[256];
    size_t last_len;
} Cap;
static int cap_send(void *ctx, const uint8_t *data, size_t len) {
    Cap *c = (Cap *)ctx;
    assert(len >= ESPB_CTL_FRAME_OVERHEAD + 1u);
    c->last_status = data[ESPB_CTL_HEADER_SIZE];
    c->last_len = len - ESPB_CTL_FRAME_OVERHEAD - 1u;
    if (c->last_len > 0u && c->last_len <= sizeof(c->last_payload)) {
        memcpy(c->last_payload, data + ESPB_CTL_HEADER_SIZE + 1u, c->last_len);
    }
    return (int)len;
}
static EspbCtlStatus send_cmd(EspbMgrCtl *ctl, uint8_t cmd, const uint8_t *pl, uint16_t pl_len) {
    uint8_t frame[512];
    size_t flen = espb_mgr_ctl_encode_frame(ESPB_CTL_TYPE_REQ, 1u, cmd, 0u, pl, pl_len, frame, sizeof(frame));
    assert(flen > 0u);
    return espb_mgr_ctl_handle_frame(ctl, frame, flen);
}

typedef struct {
    uint32_t ids[32];
    uint8_t cmds[32];
    size_t n;
    bool has_deny;
    uint32_t deny_id;
    uint8_t deny_cmd;
} AuthLog;
static bool record_auth(void *ctx, uint8_t cmd, uint32_t module_id) {
    AuthLog *l = (AuthLog *)ctx;
    if (l->n < 32u) {
        l->cmds[l->n] = cmd;
        l->ids[l->n] = module_id;
        l->n++;
    }
    if (l->has_deny && l->deny_id == module_id && (l->deny_cmd == 0u || l->deny_cmd == cmd)) {
        return false;
    }
    return true;
}

static bool s_test_reboot_allowed = true;

static bool test_reboot_cb(void *ctx) {
    int *cnt = (int *)ctx;
    (*cnt)++;
    return s_test_reboot_allowed;
}

static int32_t s_stop_cb_calls = 0;
static int32_t s_stop_cb_reason = 0;
static int32_t s_stop_cb_worker_tok = -1;
static bool s_stop_cb_leave_worker = false;
static EspbManager *s_stop_cb_mgr = NULL;
static bool s_stop_cb_try_start = false;
static EspbResult s_stop_cb_start_result = ESPB_OK;

static EspbResult test_on_stop_cb(void *ctx, const Value *args, uint32_t num_args, Value *out_res) {
    (void)ctx; (void)out_res;
    s_stop_cb_calls++;
    s_stop_cb_reason = (num_args >= 1u) ? args[0].i32 : -1;
    if (s_stop_cb_leave_worker && s_stop_cb_worker_tok > 0) {
        espb_c_worker_leave(s_stop_cb_worker_tok);
    }
    if (s_stop_cb_try_start && s_stop_cb_mgr) {
        s_stop_cb_start_result = espb_mgr_run_module(s_stop_cb_mgr, 0x502u, NULL, 0u, NULL);
    }
    return ESPB_OK;
}

int main(void) {
    _Static_assert(sizeof(EspbMgrManifestEntry) == 100u,
                   "EspbMgrManifestEntry wire size must be 100 bytes");

    memset(s_src_mem, 0xFF, sizeof(s_src_mem));
    EspbManager mgr; memset(&mgr, 0, sizeof(mgr));
    EspbMgrConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.src_partition_label = "espb_src";
    assert(espb_mgr_init(&mgr, &cfg) == ESPB_OK);

    /* Create modules: 1 (provider A), 2 (dependent B pinned by host), 3 (dependent C), 4 (target D) */
    store_and_upsert(&mgr, 1u, 10u, 0u, "main");
    store_and_upsert(&mgr, 2u, 20u, 1u, "main");
    store_and_upsert(&mgr, 3u, 30u, 1u, "main");
    store_and_upsert(&mgr, 4u, 40u, 0u, "main");
    assert(espb_mgr_run_module(&mgr, 1u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_run_module(&mgr, 2u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_run_module(&mgr, 3u, NULL, 0u, NULL) == ESPB_OK);

    /* ---- Test P1: else if (cascade) must NOT stop provider A if dependent B fails to stop ---- */
    EspbContractHandle h_b = {0};
    assert(espb_mgr_contract_export_native(&mgr, 3u, 1u, "svc_b", dummy_native_fn, NULL) == ESPB_OK);
    assert(espb_mgr_contract_bind(&mgr, 0u, 3u, 0u, 1u, &h_b) == ESPB_OK);
    assert(espb_mgr_stop_module_ex(&mgr, 1u, ESPB_MGR_TRANS_CASCADE) == ESPB_ERR_INVALID_STATE);
    assert(is_active(&mgr, 1u));
    assert(!is_active(&mgr, 2u)); /* stopped before pinned dependent 3 failed */
    assert(is_active(&mgr, 3u));

    /* Partial cascade rollback on stop_ex and remove_ex must keep A active and restore C. */
    assert(espb_mgr_run_module(&mgr, 2u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_stop_module_ex(&mgr, 1u, ESPB_MGR_TRANS_CASCADE | ESPB_MGR_TRANS_ROLLBACK)
           == ESPB_ERR_INVALID_STATE);
    assert(is_active(&mgr, 1u));
    assert(is_active(&mgr, 2u));
    assert(is_active(&mgr, 3u));
    assert(espb_mgr_remove_module_ex(&mgr, 1u, true, ESPB_MGR_TRANS_CASCADE | ESPB_MGR_TRANS_ROLLBACK)
           == ESPB_ERR_INVALID_STATE);
    assert(is_active(&mgr, 1u));
    assert(is_active(&mgr, 2u));
    assert(is_active(&mgr, 3u));

    /* Partial cascade rollback inside switch_module_ex() */
    EspbMgrTransReport rep;
    assert(espb_mgr_switch_module_ex(&mgr, 1u, 4u, ESPB_MGR_TRANS_CASCADE | ESPB_MGR_TRANS_ROLLBACK,
                                     NULL, 0u, NULL, &rep) == ESPB_ERR_INVALID_STATE);
    assert(rep.rollback_attempted && rep.rollback_ok);
    assert(rep.failed_module_id == 1u);
    assert(is_active(&mgr, 1u));
    assert(is_active(&mgr, 2u));
    assert(is_active(&mgr, 3u));
    assert(!is_active(&mgr, 4u));

    /* Release external ref on B and cascade stop A cleanly. */
    espb_mgr_contract_unbind(&mgr, &h_b);
    assert(espb_mgr_stop_module_ex(&mgr, 1u, ESPB_MGR_TRANS_CASCADE) == ESPB_OK);
    assert(!is_active(&mgr, 1u) && !is_active(&mgr, 2u) && !is_active(&mgr, 3u));

    /* ---- Test P2: activate_set() keep_ids must include live contract providers & callback slots ---- */
    store_and_upsert(&mgr, 5u, 50u, 0u, "main"); /* consumer WITHOUT depends_on */
    store_and_upsert(&mgr, 6u, 60u, 0u, "main"); /* cb provider WITHOUT depends_on */
    assert(espb_mgr_run_module(&mgr, 1u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_run_module(&mgr, 5u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_run_module(&mgr, 6u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_run_module(&mgr, 4u, NULL, 0u, NULL) == ESPB_OK);
    assert(espb_mgr_contract_export_native(&mgr, 1u, 1u, "prov_fn", dummy_native_fn, NULL) == ESPB_OK);
    EspbContractHandle h_5_1 = {0};
    assert(espb_mgr_contract_bind(&mgr, 5u, 1u, 0u, 1u, &h_5_1) == ESPB_OK);
    assert(espb_mgr_contract_add_cb_slot(&mgr, 6u, 2u, "on_evt") == ESPB_OK);
    EspbContractSubHandle sub_5_6 = {0};
    assert(espb_mgr_contract_subscribe_export(&mgr, 5u, 6u, 2u, "main", &sub_5_6) == ESPB_OK);

    uint32_t keep_target = 5u;
    uint32_t started = 0u, stopped = 0u;
    assert(espb_mgr_activate_set_ex(&mgr, &keep_target, 1u, ESPB_MGR_TRANS_STOP_OTHERS,
                                    &started, &stopped, &rep) == ESPB_OK);
    assert(is_active(&mgr, 1u));  /* kept alive by live contract binding! */
    assert(is_active(&mgr, 6u));  /* kept alive by live callback subscription! */
    assert(is_active(&mgr, 5u));
    assert(!is_active(&mgr, 4u)); /* unrelated module stopped */
    espb_mgr_contract_unsubscribe(&mgr, &sub_5_6);
    espb_mgr_contract_unbind(&mgr, &h_5_1);
    assert(espb_mgr_stop_all(&mgr) == ESPB_OK);

    /* ---- Test P2: switch_module_ex rollback report (success + failure) ---- */
    assert(espb_mgr_run_module(&mgr, 1u, NULL, 0u, NULL) == ESPB_OK);
    s_fail_load_id = 4u;
    s_fail_load_count = 1u;
    assert(espb_mgr_switch_module_ex(&mgr, 1u, 4u, ESPB_MGR_TRANS_ROLLBACK,
                                     NULL, 0u, NULL, &rep) == ESPB_ERR_VALIDATION_FAILED);
    assert(rep.orig_result == ESPB_ERR_VALIDATION_FAILED);
    assert(rep.rollback_attempted && rep.rollback_ok);
    assert(rep.restored_count == 1u);
    assert(rep.failed_module_id == 4u);
    assert(rep.active_count == 1u && rep.active_ids[0] == 1u);
    assert(is_active(&mgr, 1u));

    /* ---- Test P1: espb_mgr_ctl fail-closed when auth == NULL ---- */
    Cap cap = {0};
    EspbMgrCtl ctl;
    EspbMgrCtlConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.mgr = &mgr;
    ccfg.send = cap_send;
    ccfg.send_ctx = &cap;
    assert(espb_mgr_ctl_init(&ctl, &ccfg) == ESPB_OK);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_PING, NULL, 0u) == ESPB_CTL_OK);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_CAPS, NULL, 0u) == ESPB_CTL_OK);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_STOP_ALL, NULL, 0u) == ESPB_CTL_ERR_UNAUTHORIZED);
    uint8_t st_pl[5] = { 1, 0, 0, 0, 0 };
    assert(send_cmd(&ctl, ESPB_CTL_CMD_STOP, st_pl, sizeof(st_pl)) == ESPB_CTL_ERR_UNAUTHORIZED);
    espb_mgr_ctl_deinit(&ctl);

    /* auth_all == true && auth == NULL denies even PING. */
    ccfg.auth_all = true;
    assert(espb_mgr_ctl_init(&ctl, &ccfg) == ESPB_OK);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_PING, NULL, 0u) == ESPB_CTL_ERR_UNAUTHORIZED);
    espb_mgr_ctl_deinit(&ctl);

    /* ---- Test P1: per-command auth IDs + P2 rollback diagnostic + P3 100B UPSERT ---- */
    AuthLog alog;
    memset(&alog, 0, sizeof(alog));
    ccfg.auth_all = false;
    ccfg.auth = record_auth;
    ccfg.auth_ctx = &alog;
    assert(espb_mgr_ctl_init(&ctl, &ccfg) == ESPB_OK);

    /* Flash upload session: auth must receive module_id=9 on BEGIN, CHUNK, COMMIT! */
    uint8_t blob9[64];
    make_fake_espb(blob9, sizeof(blob9), 9u);
    uint32_t crc9 = espb_blob_calc_bytes_crc32(blob9, sizeof(blob9));
    uint8_t up_begin[16] = {0};
    wr_u32(up_begin + 0, 9u);
    wr_u32(up_begin + 4, 1u);
    wr_u32(up_begin + 8, sizeof(blob9));
    alog.n = 0u;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_UPLOAD_BEGIN, up_begin, sizeof(up_begin)) == ESPB_CTL_OK);
    uint8_t up_chunk[4 + 64];
    wr_u32(up_chunk, 0u);
    memcpy(up_chunk + 4, blob9, sizeof(blob9));
    assert(send_cmd(&ctl, ESPB_CTL_CMD_UPLOAD_CHUNK, up_chunk, sizeof(up_chunk)) == ESPB_CTL_OK);
    uint8_t up_commit[4];
    wr_u32(up_commit, crc9);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_UPLOAD_COMMIT, up_commit, sizeof(up_commit)) == ESPB_CTL_OK);
    assert(alog.n == 3u);
    assert(alog.ids[0] == 9u && alog.cmds[0] == ESPB_CTL_CMD_UPLOAD_BEGIN);
    assert(alog.ids[1] == 9u && alog.cmds[1] == ESPB_CTL_CMD_UPLOAD_CHUNK);
    assert(alog.ids[2] == 9u && alog.cmds[2] == ESPB_CTL_CMD_UPLOAD_COMMIT);

    /* RAM upload session: auth must receive ram_module_id=11, and denied COMMIT preserves session */
    uint8_t ram_begin[96];
    memset(ram_begin, 0, sizeof(ram_begin));
    wr_u32(ram_begin + 0, 11u);
    wr_u32(ram_begin + 4, 1u);
    wr_u32(ram_begin + 8, sizeof(blob9));
    ram_begin[12] = ESPB_MGR_ROLE_ONESHOT;
    ram_begin[13] = ESPB_MGR_EXEC_INTERP;
    strcpy((char *)ram_begin + 32, "main");
    alog.n = 0u;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_RAM_BEGIN, ram_begin, sizeof(ram_begin)) == ESPB_CTL_OK);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_RAM_CHUNK, up_chunk, sizeof(up_chunk)) == ESPB_CTL_OK);
    alog.has_deny = true; alog.deny_id = 11u; alog.deny_cmd = ESPB_CTL_CMD_RAM_COMMIT_RUN;
    uint8_t ram_commit[5];
    wr_u32(ram_commit, crc9); ram_commit[4] = 0u;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_RAM_COMMIT_RUN, ram_commit, sizeof(ram_commit)) == ESPB_CTL_ERR_UNAUTHORIZED);
    assert(ctl.ram_active);
    alog.has_deny = false;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_RAM_ABORT, NULL, 0u) == ESPB_CTL_OK);
    assert(alog.n == 4u);
    assert(alog.ids[0] == 11u && alog.ids[1] == 11u && alog.ids[2] == 11u && alog.ids[3] == 11u);

    /* SWITCH must authorize BOTH old_id AND new_id! */
    uint8_t sw_pl[13];
    wr_u32(sw_pl + 0, 1u);
    wr_u32(sw_pl + 4, 4u);
    wr_u32(sw_pl + 8, ESPB_MGR_TRANS_ROLLBACK);
    sw_pl[12] = 0u;
    alog.n = 0u; alog.has_deny = true; alog.deny_id = 4u; alog.deny_cmd = ESPB_CTL_CMD_SWITCH;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_SWITCH, sw_pl, sizeof(sw_pl)) == ESPB_CTL_ERR_UNAUTHORIZED);
    assert(alog.n == 2u && alog.ids[0] == 1u && alog.ids[1] == 4u);
    alog.has_deny = false;

    /* SWITCH rollback FAILURE surfaces ESPB_CTL_ERR_ROLLBACK_FAILED + diagnostic payload */
    s_fail_load_id = 0u; s_fail_load_count = 0u;
    s_fail_load_after_id = 4u;
    assert(espb_mgr_run_module(&mgr, 1u, NULL, 0u, NULL) == ESPB_OK);
    s_fail_load_id = 1u; s_fail_load_count = 1u;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_SWITCH, sw_pl, sizeof(sw_pl)) == ESPB_CTL_ERR_ROLLBACK_FAILED);
    assert(cap.last_status == ESPB_CTL_ERR_ROLLBACK_FAILED);
    assert(cap.last_len >= 8u);
    assert(cap.last_payload[1] == 1u); /* rollback_attempted */
    assert(cap.last_payload[2] == 0u); /* rollback_ok == false */
    assert(rd_u32(cap.last_payload + 4) == 4u); /* failed_module_id */
    s_fail_load_id = 0u; s_fail_load_after_id = 0u;

    /* ACTIVATE_SET must authorize 0 (STOP_OTHERS) and every target ID! */
    uint8_t act_pl[5 + 8];
    wr_u32(act_pl + 0, ESPB_MGR_TRANS_STOP_OTHERS);
    act_pl[4] = 2u;
    wr_u32(act_pl + 5, 1u);
    wr_u32(act_pl + 9, 4u);
    alog.n = 0u; alog.has_deny = true; alog.deny_id = 4u; alog.deny_cmd = ESPB_CTL_CMD_ACTIVATE_SET;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_ACTIVATE_SET, act_pl, sizeof(act_pl)) == ESPB_CTL_ERR_UNAUTHORIZED);
    assert(alog.n == 3u && alog.ids[0] == 0u && alog.ids[1] == 1u && alog.ids[2] == 4u);
    alog.has_deny = false;

    /* P3: UPSERT accepts exact 100-byte payload, rejects 99-byte payload */
    EspbMgrManifestEntry me9;
    memset(&me9, 0, sizeof(me9));
    me9.module_id = 9u;
    me9.module_version = 1u;
    me9.source_crc32 = crc9;
    me9.role = ESPB_MGR_ROLE_ONESHOT;
    me9.exec_policy = ESPB_MGR_EXEC_INTERP;
    me9.flags = ESPB_MGR_FLAG_ENABLED;
    strcpy(me9.entry_name, "main");
    assert(send_cmd(&ctl, ESPB_CTL_CMD_UPSERT, (const uint8_t *)&me9, 99u) == ESPB_CTL_ERR_INVALID);
    assert(send_cmd(&ctl, ESPB_CTL_CMD_UPSERT, (const uint8_t *)&me9, 100u) == ESPB_CTL_OK);

    /* REBOOT (0x47): requires auth, returns UNSUPPORTED when reboot == NULL, fires hook when set */
    alog.n = 0u; alog.has_deny = true; alog.deny_id = 0u; alog.deny_cmd = ESPB_CTL_CMD_REBOOT;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_REBOOT, NULL, 0u) == ESPB_CTL_ERR_UNAUTHORIZED);
    alog.has_deny = false;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_REBOOT, NULL, 0u) == ESPB_CTL_ERR_UNSUPPORTED);
    espb_mgr_ctl_deinit(&ctl);
    int reboot_calls = 0;
    ccfg.reboot = test_reboot_cb;
    ccfg.reboot_ctx = &reboot_calls;
    assert(espb_mgr_ctl_init(&ctl, &ccfg) == ESPB_OK);
    s_test_reboot_allowed = false;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_REBOOT, NULL, 0u) == ESPB_CTL_ERR_RUNTIME);
    assert(reboot_calls == 1 && cap.last_status == ESPB_CTL_ERR_RUNTIME);
    s_test_reboot_allowed = true;
    assert(send_cmd(&ctl, ESPB_CTL_CMD_REBOOT, NULL, 0u) == ESPB_CTL_OK);
    assert(reboot_calls == 2 && cap.last_status == ESPB_CTL_OK);

    espb_mgr_ctl_deinit(&ctl);
    espb_mgr_deinit(&mgr);

    /* Blob store: stale byte only at start of pool must not skip erased slot at +16. */
    {
        memset(s_src_mem, 0xFF, sizeof(s_src_mem));
        s_pool_erase_count = 0u;
        EspbBlobStore bs;
        EspbBlobStoreConfig bcfg = {
            .partition_label = "espb_src",
            .partition_subtype = ESP_PARTITION_SUBTYPE_ANY,
            .magic_sb = 0x53425045u,
            .format_version = 1u,
            .mmap_type = ESP_PARTITION_MMAP_DATA,
        };
        assert(espb_blob_store_init(&bs, &bcfg) == ESPB_OK);
        s_src_mem[ESPB_BLOB_OFF_POOL + 3u] = 0x5Au;
        EspbBlobWriter w;
        assert(espb_blob_store_write_begin(&bs, &w, 0x9001u, 1u, 0u, 0u, 0u, 0u, 64u) == ESPB_OK);
        assert(w.data_offset == ESPB_BLOB_OFF_POOL + ESPB_BLOB_OBJECT_ALIGN);
        assert(s_pool_erase_count == 0u);
        espb_blob_store_write_abort(&w);

        /* Stale byte at tail of candidate span still skips straight past that span. */
        memset(s_src_mem + ESPB_BLOB_OFF_POOL, 0xFF, 0x1000u);
        s_src_mem[ESPB_BLOB_OFF_POOL + 63u] = 0x5Au;
        assert(espb_blob_store_write_begin(&bs, &w, 0x9002u, 1u, 0u, 0u, 0u, 0u, 64u) == ESPB_OK);
        assert(w.data_offset == ESPB_BLOB_OFF_POOL + 64u);
        assert(s_pool_erase_count == 0u);
        espb_blob_store_write_abort(&w);

        /* Stale byte past chunk boundary (>128B) also jumps accurately without skipping +16. */
        memset(s_src_mem + ESPB_BLOB_OFF_POOL, 0xFF, 0x1000u);
        s_src_mem[ESPB_BLOB_OFF_POOL + 1u] = 0xAAu;
        assert(espb_blob_store_write_begin(&bs, &w, 0x9003u, 1u, 0u, 0u, 0u, 0u, 256u) == ESPB_OK);
        assert(w.data_offset == ESPB_BLOB_OFF_POOL + ESPB_BLOB_OBJECT_ALIGN);
        assert(s_pool_erase_count == 0u);
        espb_blob_store_write_abort(&w);

        espb_blob_store_deinit(&bs);
    }

    /* Cooperative stop & background worker drain tests */
    {
        memset(s_src_mem, 0xFF, sizeof(s_src_mem));
        s_pool_erase_count = 0u;
        EspbMgrConfig wmcfg = espb_mgr_default_config();
        wmcfg.stop_timeout_ms = 50u;
        static EspbManager wmgr;
        memset(&wmgr, 0, sizeof(wmgr));
        assert(espb_mgr_init(&wmgr, &wmcfg) == ESPB_OK);
        espb_contract_host_bind_manager(&wmgr);

        /* Upload v1 (0x501) and v2 (0x502) */
        uint8_t img1[64], img2[64];
        make_fake_espb(img1, sizeof(img1), 0x501u);
        make_fake_espb(img2, sizeof(img2), 0x502u);
        uint32_t crc1 = 0u, crc2 = 0u;
        assert(espb_mgr_put_module(&wmgr, 0x501u, 1u, img1, sizeof(img1), 0u, &crc1) == ESPB_OK);
        assert(espb_mgr_put_module(&wmgr, 0x502u, 2u, img2, sizeof(img2), 0u, &crc2) == ESPB_OK);
        EspbMgrManifestEntry me1, me2;
        memset(&me1, 0, sizeof(me1));
        memset(&me2, 0, sizeof(me2));
        me1.module_id = 0x501u; me1.module_version = 1u; me1.source_crc32 = crc1;
        me1.role = ESPB_MGR_ROLE_RESIDENT; me1.exec_policy = ESPB_MGR_EXEC_INTERP;
        me1.flags = ESPB_MGR_FLAG_ENABLED; strcpy(me1.entry_name, "main");
        me2.module_id = 0x502u; me2.module_version = 2u; me2.source_crc32 = crc2;
        me2.role = ESPB_MGR_ROLE_RESIDENT; me2.exec_policy = ESPB_MGR_EXEC_INTERP;
        me2.flags = ESPB_MGR_FLAG_ENABLED; strcpy(me2.entry_name, "main");
        assert(espb_mgr_upsert_entry(&wmgr, &me1) == ESPB_OK);
        assert(espb_mgr_upsert_entry(&wmgr, &me2) == ESPB_OK);

        /* Start v1, enter a worker, verify STOP times out and retains the slot safely. */
        assert(espb_mgr_run_module(&wmgr, 0x501u, NULL, 0u, NULL) == ESPB_OK);
        assert(espb_c_should_stop(0x501u) == 0);
        int32_t tok1 = espb_c_worker_enter(0x501u);
        assert(tok1 > 0);
        assert(espb_c_worker_should_stop(tok1) == 0);

        assert(espb_mgr_contract_add_cb_slot(&wmgr, 0x501u, ESPB_CONTRACT_SLOT_STOP, "on_stop") == ESPB_OK);
        EspbContractSubHandle sub;
        s_stop_cb_calls = 0; s_stop_cb_reason = 0; s_stop_cb_leave_worker = false;
        assert(espb_mgr_contract_subscribe_native(
            &wmgr, ESPB_CONTRACT_HOST_ID, 0x501u, ESPB_CONTRACT_SLOT_STOP, test_on_stop_cb, NULL, &sub) == ESPB_OK);

        assert(espb_mgr_stop_module_ex(&wmgr, 0x501u, 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_get_active_count(&wmgr) == 1u); /* Slot NOT freed under live worker! */
        assert(espb_c_should_stop(0x501u) == 1);
        assert(espb_c_worker_should_stop(tok1) == 1);
        assert(espb_c_worker_stop_reason(tok1) == ESPB_MGR_STOP_REASON_STOP);
        assert(s_stop_cb_calls == 1 && s_stop_cb_reason == (int32_t)ESPB_MGR_STOP_REASON_STOP);
        /* New workers cannot enter once stop is requested. */
        assert(espb_c_worker_enter(0x501u) < 0);
        /* Repeated STOP does not re-emit ESPB_CONTRACT_SLOT_STOP. */
        assert(espb_mgr_stop_module_ex(&wmgr, 0x501u, 0u) == ESPB_ERR_INVALID_STATE);
        assert(s_stop_cb_calls == 1);
        /* UPDATE cannot overwrite the first STOP reason while workers drain. */
        assert(espb_mgr_switch_module(&wmgr, 0x501u, 0x502u, 0u, NULL, 0u, NULL) == ESPB_ERR_INVALID_STATE);
        assert(espb_c_worker_stop_reason(tok1) == ESPB_MGR_STOP_REASON_STOP);
        assert(s_stop_cb_calls == 1 && s_stop_cb_reason == (int32_t)ESPB_MGR_STOP_REASON_STOP);
        /* stop_all also respects live workers and retains busy slot. */
        assert(espb_mgr_stop_all(&wmgr) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_get_active_count(&wmgr) == 1u);

        /* Once worker leaves, STOP completes immediately. */
        espb_c_worker_leave(tok1);
        assert(espb_mgr_stop_module_ex(&wmgr, 0x501u, 0u) == ESPB_OK);
        assert(espb_mgr_get_active_count(&wmgr) == 0u);

        /* SWITCH passes ESPB_MGR_STOP_REASON_UPDATE; callback releases worker -> clean atomic switch. */
        assert(espb_mgr_run_module(&wmgr, 0x501u, NULL, 0u, NULL) == ESPB_OK);
        int32_t tok_upd = espb_c_worker_enter(0x501u);
        assert(tok_upd > 0 && tok_upd != tok1);
        assert(espb_mgr_contract_add_cb_slot(&wmgr, 0x501u, ESPB_CONTRACT_SLOT_STOP, "on_stop") == ESPB_OK);
        s_stop_cb_calls = 0; s_stop_cb_reason = 0;
        s_stop_cb_worker_tok = tok_upd; s_stop_cb_leave_worker = true;
        assert(espb_mgr_contract_subscribe_native(
            &wmgr, ESPB_CONTRACT_HOST_ID, 0x501u, ESPB_CONTRACT_SLOT_STOP, test_on_stop_cb, NULL, &sub) == ESPB_OK);

        assert(espb_mgr_switch_module(&wmgr, 0x501u, 0x502u, ESPB_MGR_TRANS_ROLLBACK, NULL, 0u, NULL) == ESPB_OK);
        assert(s_stop_cb_calls == 1 && s_stop_cb_reason == (int32_t)ESPB_MGR_STOP_REASON_UPDATE);
        assert(espb_c_worker_should_stop(tok_upd) == 1);
        /* Generation safety: stale token from v1 cannot decrement v2 worker count. */
        int32_t tok2 = espb_c_worker_enter(0x502u);
        assert(tok2 > 0);
        espb_c_worker_leave(tok_upd);
        assert(espb_mgr_stop_module_ex(&wmgr, 0x502u, 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_get_active_count(&wmgr) == 1u);
        espb_c_worker_leave(tok2);
        assert(espb_mgr_stop_module_ex(&wmgr, 0x502u, 0u) == ESPB_OK);

        /* REMOVE signals ESPB_MGR_STOP_REASON_REMOVE on a fresh running module. */
        assert(espb_mgr_run_module(&wmgr, 0x502u, NULL, 0u, NULL) == ESPB_OK);
        assert(espb_mgr_contract_add_cb_slot(&wmgr, 0x502u, ESPB_CONTRACT_SLOT_STOP, "on_stop") == ESPB_OK);
        s_stop_cb_calls = 0; s_stop_cb_reason = 0; s_stop_cb_leave_worker = false;
        assert(espb_mgr_contract_subscribe_native(
            &wmgr, ESPB_CONTRACT_HOST_ID, 0x502u, ESPB_CONTRACT_SLOT_STOP, test_on_stop_cb, NULL, &sub) == ESPB_OK);
        assert(espb_mgr_remove_module_ex(&wmgr, 0x502u, 0u, 0u) == ESPB_OK);
        assert(s_stop_cb_calls == 1 && s_stop_cb_reason == (int32_t)ESPB_MGR_STOP_REASON_REMOVE);

        /* deinit timeout retains active code/state and closes admission until retry. */
        assert(espb_mgr_run_module(&wmgr, 0x501u, NULL, 0u, NULL) == ESPB_OK);
        int32_t tok_deinit = espb_c_worker_enter(0x501u);
        assert(tok_deinit > 0);
        assert(espb_mgr_contract_add_cb_slot(&wmgr, 0x501u, ESPB_CONTRACT_SLOT_STOP, "on_stop") == ESPB_OK);
        s_stop_cb_calls = 0; s_stop_cb_reason = 0; s_stop_cb_leave_worker = false;
        s_stop_cb_mgr = &wmgr; s_stop_cb_try_start = true; s_stop_cb_start_result = ESPB_OK;
        assert(espb_mgr_contract_subscribe_native(
            &wmgr, ESPB_CONTRACT_HOST_ID, 0x501u, ESPB_CONTRACT_SLOT_STOP, test_on_stop_cb, NULL, &sub) == ESPB_OK);
        espb_mgr_deinit(&wmgr); /* Deliberately times out with one registered worker. */
        assert(wmgr.initialized && wmgr.shutting_down && wmgr.lock != NULL);
        /* Re-init must not memset a manager whose worker still owns module code. */
        assert(espb_mgr_init(&wmgr, &wmcfg) == ESPB_ERR_INVALID_STATE);
        assert(wmgr.initialized && wmgr.shutting_down && wmgr.lock != NULL);
        EspbMgrUpload blocked_upload;
        assert(espb_mgr_upload_begin(&wmgr, &blocked_upload, 0x503u, 1u,
                                     sizeof(img1), 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_run_module(&wmgr, 0x501u, NULL, 0u, NULL) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_stop_all(&wmgr) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_get_active_count(&wmgr) == 1u);
        assert(s_stop_cb_calls == 1 && s_stop_cb_reason == (int32_t)ESPB_MGR_STOP_REASON_DEINIT);
        assert(s_stop_cb_start_result == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_enqueue_run_sequence(&wmgr, 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_enqueue_run_module(&wmgr, 0x501u, 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_mgr_enqueue_stop_all(&wmgr, 0u) == ESPB_ERR_INVALID_STATE);
        assert(espb_c_worker_stop_reason(tok_deinit) == ESPB_MGR_STOP_REASON_DEINIT);
        assert(espb_c_worker_enter(0x501u) < 0);
        espb_c_worker_leave(tok_deinit);
        s_stop_cb_try_start = false;
        espb_mgr_deinit(&wmgr); /* Retry after worker exit; now release is safe. */
        assert(!wmgr.initialized && wmgr.lock == NULL);
        espb_contract_host_bind_manager(NULL);
    }

    puts("MGR_CTL_TEST=PASS");
    return 0;
}

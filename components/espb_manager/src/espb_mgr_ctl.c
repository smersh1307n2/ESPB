/*
 * espb_mgr_ctl - Transport-agnostic compact binary control protocol for EspbManager.
 * Compiled only when CONFIG_ESPB_MGR_ENABLE_CTL=y (and BLOB_STORE or AOT is enabled).
 */
#include "espb_mgr_ctl.h"
#if defined(CONFIG_ESPB_DEMO_LONG_CTL_WDT_GUARD) && CONFIG_ESPB_DEMO_LONG_CTL_WDT_GUARD
#include "freertos/task.h"
#endif

#if ((defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
     (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)) && \
    (defined(CONFIG_ESPB_MGR_ENABLE_CTL) && CONFIG_ESPB_MGR_ENABLE_CTL)

#include <stdlib.h>
#include <string.h>

static inline uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_u64_le(const uint8_t *p) {
    return (uint64_t)rd_u32_le(p) | ((uint64_t)rd_u32_le(p + 4u) << 32);
}

static inline void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void wr_u64_le(uint8_t *p, uint64_t v) {
    wr_u32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_u32_le(p + 4u, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

size_t espb_mgr_ctl_encode_frame(uint8_t type,
                                 uint16_t seq,
                                 uint8_t cmd,
                                 uint8_t flags,
                                 const uint8_t *payload,
                                 uint16_t payload_len,
                                 uint8_t *out_frame,
                                 size_t out_cap) {
    const size_t total = (size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)payload_len;
    if (!out_frame || out_cap < total || (payload_len > 0u && !payload)) {
        return 0u;
    }
    out_frame[0] = ESPB_CTL_MAGIC_0;
    out_frame[1] = ESPB_CTL_MAGIC_1;
    out_frame[2] = ESPB_CTL_PROTO_VERSION;
    out_frame[3] = type;
    wr_u16_le(out_frame + 4u, seq);
    out_frame[6] = cmd;
    out_frame[7] = flags;
    wr_u16_le(out_frame + 8u, payload_len);
    if (payload_len > 0u) {
        memcpy(out_frame + ESPB_CTL_HEADER_SIZE, payload, payload_len);
    }
    const uint32_t crc = espb_blob_calc_bytes_crc32(
        out_frame, (size_t)ESPB_CTL_HEADER_SIZE + (size_t)payload_len);
    wr_u32_le(out_frame + ESPB_CTL_HEADER_SIZE + payload_len, crc);
    return total;
}

static void send_resp(EspbMgrCtl *ctl,
                      uint16_t seq,
                      uint8_t cmd,
                      uint8_t status,
                      const uint8_t *data,
                      uint16_t data_len) {
    if (!ctl || !ctl->cfg.send || !ctl->tx_buf) {
        return;
    }
    if ((size_t)data_len + 1u > ctl->cfg.max_frame_size) {
        status = ESPB_CTL_ERR_OVERFLOW;
        data = NULL;
        data_len = 0u;
    }
    const uint16_t payload_len = (uint16_t)(1u + data_len);
    if ((size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)payload_len > ctl->tx_cap) {
        return;
    }
    ctl->tx_buf[0] = ESPB_CTL_MAGIC_0;
    ctl->tx_buf[1] = ESPB_CTL_MAGIC_1;
    ctl->tx_buf[2] = ESPB_CTL_PROTO_VERSION;
    ctl->tx_buf[3] = ESPB_CTL_TYPE_RESP;
    wr_u16_le(ctl->tx_buf + 4u, seq);
    ctl->tx_buf[6] = cmd;
    ctl->tx_buf[7] = 0u;
    wr_u16_le(ctl->tx_buf + 8u, payload_len);
    ctl->tx_buf[ESPB_CTL_HEADER_SIZE] = status;
    if (data_len > 0u && data) {
        memcpy(ctl->tx_buf + ESPB_CTL_HEADER_SIZE + 1u, data, data_len);
    }
    const uint32_t crc = espb_blob_calc_bytes_crc32(
        ctl->tx_buf, (size_t)ESPB_CTL_HEADER_SIZE + (size_t)payload_len);
    wr_u32_le(ctl->tx_buf + ESPB_CTL_HEADER_SIZE + payload_len, crc);
    (void)ctl->cfg.send(ctl->cfg.send_ctx, ctl->tx_buf,
                        (size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)payload_len);
}

static uint8_t map_espb_result(EspbResult res) {
    switch (res) {
        case ESPB_OK:                    return ESPB_CTL_OK;
        case ESPB_ERR_INVALID_OPERAND:   return ESPB_CTL_ERR_INVALID;
        case ESPB_ERR_UNSUPPORTED:
        case ESPB_ERR_FEATURE_NOT_SUPPORTED:
                                         return ESPB_CTL_ERR_UNSUPPORTED;
        case ESPB_ERR_SECTION_NOT_FOUND: return ESPB_CTL_ERR_NOT_FOUND;
        case ESPB_ERR_OUT_OF_MEMORY:
        case ESPB_ERR_MEMORY_ALLOC:      return ESPB_CTL_ERR_NO_MEM;
        case ESPB_ERR_INVALID_MAGIC:     return ESPB_CTL_ERR_BAD_MAGIC;
        case ESPB_ERR_VALIDATION_FAILED: return ESPB_CTL_ERR_CRC;
        case ESPB_ERR_INVALID_STATE:     return ESPB_CTL_ERR_BUSY_STATE;
        default:                         return ESPB_CTL_ERR_RUNTIME;
    }
}

static uint8_t map_stop_or_remove_result(EspbManager *mgr, uint32_t module_id, EspbResult res) {
    if (res == ESPB_ERR_INVALID_STATE && module_id != 0u) {
        EspbMgrModuleStatus st;
        EspbMgrModuleStatus *items = (EspbMgrModuleStatus *)malloc(
            sizeof(EspbMgrModuleStatus) * (ESPB_MGR_MAX_MANIFEST_ENTRIES + ESPB_MGR_MAX_ACTIVE_SLOTS));
        if (items) {
            uint32_t n = 0u;
            if (espb_mgr_list_modules(mgr, items,
                    ESPB_MGR_MAX_MANIFEST_ENTRIES + ESPB_MGR_MAX_ACTIVE_SLOTS, &n) == ESPB_OK) {
                for (uint32_t i = 0u; i < n; ++i) {
                    if (items[i].module_id == module_id && items[i].active_refcount > 0u) {
                        st = items[i];
                        free(items);
                        (void)st;
                        return ESPB_CTL_ERR_BUSY_REFCOUNT;
                    }
                }
            }
            free(items);
        }
    }
    return map_espb_result(res);
}

static bool is_read_only_cmd(uint8_t cmd) {
    return cmd == ESPB_CTL_CMD_PING || cmd == ESPB_CTL_CMD_CAPS ||
           cmd == ESPB_CTL_CMD_STATUS || cmd == ESPB_CTL_CMD_LIST;
}

static bool check_auth(EspbMgrCtl *ctl, uint8_t cmd, uint32_t module_id) {
    if (!ctl->cfg.auth_all && is_read_only_cmd(cmd)) {
        return true;
    }
    if (!ctl->cfg.auth) {
        return ctl->cfg.allow_unauthenticated;
    }
    return ctl->cfg.auth(ctl->cfg.auth_ctx, cmd, module_id);
}

static EspbCtlStatus deny_auth(EspbMgrCtl *ctl, uint16_t seq, uint8_t cmd) {
    send_resp(ctl, seq, cmd, ESPB_CTL_ERR_UNAUTHORIZED, NULL, 0u);
    return ESPB_CTL_ERR_UNAUTHORIZED;
}

static EspbCtlStatus send_trans_error(EspbMgrCtl *ctl,
                                      uint16_t seq,
                                      uint8_t cmd,
                                      uint8_t orig_status,
                                      const EspbMgrTransReport *report) {
    const uint8_t frame_status = (report->rollback_attempted && !report->rollback_ok)
        ? (uint8_t)ESPB_CTL_ERR_ROLLBACK_FAILED
        : orig_status;
    const uint32_t active_n = (report->active_count <= ESPB_MGR_MAX_ACTIVE_SLOTS)
        ? report->active_count : ESPB_MGR_MAX_ACTIVE_SLOTS;
    uint8_t diag[8u + ESPB_MGR_MAX_ACTIVE_SLOTS * 4u];
    diag[0] = orig_status;
    diag[1] = report->rollback_attempted ? 1u : 0u;
    diag[2] = report->rollback_ok ? 1u : 0u;
    diag[3] = (uint8_t)active_n;
    wr_u32_le(diag + 4u, report->failed_module_id);
    for (uint32_t i = 0u; i < active_n; ++i) {
        wr_u32_le(diag + 8u + i * 4u, report->active_ids[i]);
    }
    send_resp(ctl, seq, cmd, frame_status, diag, (uint16_t)(8u + active_n * 4u));
    return (EspbCtlStatus)frame_status;
}

static void abort_ram_session(EspbMgrCtl *ctl) {
    if (ctl->ram_buf) {
        free(ctl->ram_buf);
        ctl->ram_buf = NULL;
    }
    ctl->ram_active = false;
    ctl->ram_expected = 0u;
    ctl->ram_received = 0u;
    ctl->ram_module_id = 0u;
}

static void abort_flash_session(EspbMgrCtl *ctl) {
    if (ctl->flash_upload.active) {
        espb_mgr_upload_abort(ctl->cfg.mgr, &ctl->flash_upload);
    }
    ctl->flash_module_id = 0u;
    ctl->flash_expected = 0u;
    ctl->flash_received = 0u;
}

static void wr_space_info(uint8_t *out, const EspbBlobSpaceInfo *s) {
    wr_u32_le(out + 0u,  s->partition_size);
    wr_u32_le(out + 4u,  s->pool_size);
    wr_u32_le(out + 8u,  s->used_bytes);
    wr_u32_le(out + 12u, s->free_bytes);
    wr_u32_le(out + 16u, s->largest_free_block);
    wr_u32_le(out + 20u, s->largest_unmapped_block);
    wr_u32_le(out + 24u, s->active_map_count);
}

static bool decode_args(const uint8_t *buf, size_t len, uint8_t argc,
                        Value *out_args, size_t *out_consumed) {
    if (argc > ESPB_CTL_MAX_ARGS || len < (size_t)argc * 9u) {
        return false;
    }
    for (uint8_t i = 0u; i < argc; ++i) {
        const uint8_t t = buf[i * 9u];
        const uint64_t raw = rd_u64_le(buf + i * 9u + 1u);
        switch (t) {
            case ESPB_CTL_ARG_I32: out_args[i].i32 = (int32_t)(uint32_t)raw; break;
            case ESPB_CTL_ARG_U32: out_args[i].u32 = (uint32_t)raw; break;
            case ESPB_CTL_ARG_I64: out_args[i].i64 = (int64_t)raw; break;
            case ESPB_CTL_ARG_U64: out_args[i].u64 = raw; break;
            case ESPB_CTL_ARG_F32: {
                uint32_t u = (uint32_t)raw;
                memcpy(&out_args[i].f32, &u, sizeof(float));
                break;
            }
            case ESPB_CTL_ARG_F64:
                memcpy(&out_args[i].f64, &raw, sizeof(double));
                break;
            default:
                return false;
        }
    }
    if (out_consumed) {
        *out_consumed = (size_t)argc * 9u;
    }
    return true;
}

static uint8_t session_state(const EspbMgrCtl *ctl) {
    if (ctl->flash_upload.active) return ESPB_CTL_SESSION_FLASH_UP;
    if (ctl->ram_active) return ESPB_CTL_SESSION_RAM_UP;
    return ESPB_CTL_SESSION_IDLE;
}

static EspbCtlStatus dispatch_cmd(EspbMgrCtl *ctl,
                                  uint16_t seq,
                                  uint8_t cmd,
                                  uint8_t flags,
                                  const uint8_t *payload,
                                  uint16_t payload_len) {
    (void)flags;
    EspbManager *mgr = ctl->cfg.mgr;

    switch (cmd) {
        case ESPB_CTL_CMD_PING: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            uint8_t out[4] = { ESPB_CTL_PROTO_VERSION, session_state(ctl), 0u, 0u };
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_CAPS: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            EspbMgrCapabilities caps;
            const EspbResult res = espb_mgr_get_capabilities(mgr, &caps);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            /* 11 * 4 + 2 * 28 = 100 bytes */
            uint8_t out[100];
            wr_u32_le(out + 0u,  caps.exec_caps);
            wr_u32_le(out + 4u,  caps.src_caps);
            wr_u32_le(out + 8u,  caps.feat_caps);
            wr_u32_le(out + 12u, caps.max_manifest_entries);
            wr_u32_le(out + 16u, caps.max_active_slots);
            wr_u32_le(out + 20u, caps.max_deps);
            wr_u32_le(out + 24u, caps.max_chunk_size);
            wr_u32_le(out + 28u, caps.max_ram_module_size);
            wr_u32_le(out + 32u, caps.aot_layout_hash);
            wr_u32_le(out + 36u, caps.active_count);
            wr_u32_le(out + 40u, caps.free_heap_bytes);
            wr_space_info(out + 44u, &caps.src_space);
            wr_space_info(out + 72u, &caps.aot_space);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_STATUS: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            EspbMgrCapabilities caps;
            const EspbResult res = espb_mgr_get_capabilities(mgr, &caps);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint8_t out[72];
            wr_u32_le(out + 0u, caps.active_count);
            wr_u32_le(out + 4u, caps.free_heap_bytes);
            out[8] = session_state(ctl);
            out[9] = 0u;
            wr_u16_le(out + 10u, 0u);
            wr_u32_le(out + 12u, ctl->flash_upload.active ? ctl->flash_received : ctl->ram_received);
            wr_space_info(out + 16u, &caps.src_space);
            wr_space_info(out + 44u, &caps.aot_space);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_LIST: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            /* Optional payload: [start_idx:u16][max_items:u16] */
            uint16_t start_idx = (payload_len >= 2u) ? rd_u16_le(payload) : 0u;
            uint16_t req_max = (payload_len >= 4u) ? rd_u16_le(payload + 2u) : 16u;
            enum { kItemWireSize = 48u };
            const uint32_t max_buf = (uint32_t)(ctl->cfg.max_frame_size > 16u
                ? ctl->cfg.max_frame_size - 16u : 0u);
            const uint16_t fit_max = (uint16_t)(max_buf / kItemWireSize);
            if (req_max > fit_max) req_max = fit_max;

            const uint32_t cap = ESPB_BLOB_MAX_ENTRIES + ESPB_MGR_MAX_MANIFEST_ENTRIES + ESPB_MGR_MAX_ACTIVE_SLOTS;
            EspbMgrModuleStatus *items = (EspbMgrModuleStatus *)malloc(sizeof(EspbMgrModuleStatus) * cap);
            if (!items) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_NO_MEM, NULL, 0u);
                return ESPB_CTL_ERR_NO_MEM;
            }
            uint32_t total = 0u;
            const EspbResult res = espb_mgr_list_modules(mgr, items, cap, &total);
            if (res != ESPB_OK) {
                free(items);
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint16_t emit_n = 0u;
            if ((uint32_t)start_idx < total) {
                uint32_t avail = total - (uint32_t)start_idx;
                emit_n = (avail < req_max) ? (uint16_t)avail : req_max;
            }
            const uint16_t out_len = (uint16_t)(4u + (size_t)emit_n * kItemWireSize);
            uint8_t *out = (uint8_t *)malloc(out_len);
            if (!out) {
                free(items);
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_NO_MEM, NULL, 0u);
                return ESPB_CTL_ERR_NO_MEM;
            }
            wr_u16_le(out + 0u, (uint16_t)total);
            wr_u16_le(out + 2u, emit_n);
            for (uint16_t i = 0u; i < emit_n; ++i) {
                const EspbMgrModuleStatus *s = &items[start_idx + i];
                uint8_t *w = out + 4u + (size_t)i * kItemWireSize;
                wr_u32_le(w + 0u,  s->module_id);
                wr_u32_le(w + 4u,  s->module_version);
                wr_u32_le(w + 8u,  s->source_crc32);
                wr_u32_le(w + 12u, s->source_size);
                wr_u16_le(w + 16u, s->order);
                w[18] = s->role;
                w[19] = s->exec_policy;
                w[20] = s->source_mode;
                w[21] = s->flags;
                w[22] = s->boot_attempts;
                w[23] = s->max_boot_attempts;
                w[24] = s->presence_flags;
                w[25] = s->active_kind;
                wr_u16_le(w + 26u, 0u);
                wr_u32_le(w + 28u, s->active_refcount);
                for (uint32_t d = 0u; d < ESPB_MGR_MAX_DEPS; ++d) {
                    wr_u32_le(w + 32u + d * 4u, s->depends_on[d]);
                }
            }
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, out_len);
            free(out);
            free(items);
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_UPLOAD_BEGIN: {
            /* [module_id:4][version:4][total_size:4][flags:4] */
            if (payload_len < 16u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload + 0u);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            abort_flash_session(ctl);
            abort_ram_session(ctl);
            const uint32_t mod_ver = rd_u32_le(payload + 4u);
            const uint32_t total_sz = rd_u32_le(payload + 8u);
            const uint32_t uflags = rd_u32_le(payload + 12u);
            const EspbResult res = espb_mgr_upload_begin(
                mgr, &ctl->flash_upload, mod_id, mod_ver, total_sz, uflags);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            ctl->flash_module_id = mod_id;
            ctl->flash_expected = total_sz;
            ctl->flash_received = 0u;
            uint8_t out[4];
            wr_u32_le(out, ctl->cfg.max_frame_size > 32u ? ctl->cfg.max_frame_size - 32u : 32u);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_UPLOAD_CHUNK: {
            /* [offset:4][bytes...] */
            if (!ctl->flash_upload.active || payload_len < 4u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            if (!check_auth(ctl, cmd, ctl->flash_module_id)) return deny_auth(ctl, seq, cmd);
            const uint32_t offset = rd_u32_le(payload);
            const uint32_t chunk_len = (uint32_t)(payload_len - 4u);
            if (offset != ctl->flash_received ||
                chunk_len > ctl->flash_expected - ctl->flash_received) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const EspbResult res = espb_mgr_upload_chunk(
                mgr, &ctl->flash_upload, payload + 4u, chunk_len);
            if (res != ESPB_OK) {
                abort_flash_session(ctl);
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            ctl->flash_received += chunk_len;
            uint8_t out[4];
            wr_u32_le(out, ctl->flash_received);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_UPLOAD_COMMIT: {
            /* [expected_crc32:4] */
            if (!ctl->flash_upload.active || payload_len < 4u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            if (!check_auth(ctl, cmd, ctl->flash_module_id)) return deny_auth(ctl, seq, cmd);
            const uint32_t expected_crc = rd_u32_le(payload);
            uint32_t actual_crc = 0u;
            const EspbResult res = espb_mgr_upload_commit(
                mgr, &ctl->flash_upload, expected_crc, &actual_crc);
            ctl->flash_module_id = 0u;
            ctl->flash_expected = 0u;
            ctl->flash_received = 0u;
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint8_t out[4];
            wr_u32_le(out, actual_crc);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_UPLOAD_ABORT: {
            const uint32_t abort_id = ctl->flash_upload.active ? ctl->flash_module_id : 0u;
            if (!check_auth(ctl, cmd, abort_id)) return deny_auth(ctl, seq, cmd);
            abort_flash_session(ctl);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, NULL, 0u);
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_RAM_BEGIN: {
            /* [module_id:4][version:4][total_size:4][role:1][exec_policy:1][rsv:2]
             * [depends_on[4]:16][entry_name:32][deinit_name:32] => 96 bytes */
            if (payload_len < 96u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload + 0u);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const uint32_t mod_ver = rd_u32_le(payload + 4u);
            const uint32_t total_sz = rd_u32_le(payload + 8u);
            const uint8_t role = payload[12];
            const uint8_t exec_policy = payload[13];
            if (!espb_mgr_exec_mode_supported(mgr, exec_policy)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_UNSUPPORTED, NULL, 0u);
                return ESPB_CTL_ERR_UNSUPPORTED;
            }
            if (total_sz < 4u ||
                (ctl->cfg.max_ram_size > 0u && total_sz > ctl->cfg.max_ram_size)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_NO_SPACE, NULL, 0u);
                return ESPB_CTL_ERR_NO_SPACE;
            }
            abort_flash_session(ctl);
            abort_ram_session(ctl);
            uint8_t *buf = (uint8_t *)malloc(total_sz);
            if (!buf) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_NO_MEM, NULL, 0u);
                return ESPB_CTL_ERR_NO_MEM;
            }
            ctl->ram_buf = buf;
            ctl->ram_active = true;
            ctl->ram_module_id = mod_id;
            ctl->ram_module_version = mod_ver;
            ctl->ram_expected = total_sz;
            ctl->ram_received = 0u;
            ctl->ram_role = role;
            ctl->ram_exec_policy = exec_policy;
            for (uint32_t d = 0u; d < ESPB_MGR_MAX_DEPS; ++d) {
                ctl->ram_depends_on[d] = rd_u32_le(payload + 16u + d * 4u);
            }
            memcpy(ctl->ram_entry_name, payload + 32u, ESPB_MGR_NAME_LEN);
            ctl->ram_entry_name[ESPB_MGR_NAME_LEN - 1u] = '\0';
            memcpy(ctl->ram_deinit_name, payload + 64u, ESPB_MGR_NAME_LEN);
            ctl->ram_deinit_name[ESPB_MGR_NAME_LEN - 1u] = '\0';
            uint8_t out[4];
            wr_u32_le(out, ctl->cfg.max_frame_size > 32u ? ctl->cfg.max_frame_size - 32u : 32u);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_RAM_CHUNK: {
            if (!ctl->ram_active || !ctl->ram_buf || payload_len < 4u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            if (!check_auth(ctl, cmd, ctl->ram_module_id)) return deny_auth(ctl, seq, cmd);
            const uint32_t offset = rd_u32_le(payload);
            const uint32_t chunk_len = (uint32_t)(payload_len - 4u);
            if (offset != ctl->ram_received ||
                chunk_len > ctl->ram_expected - ctl->ram_received) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            if (chunk_len > 0u) {
                memcpy(ctl->ram_buf + offset, payload + 4u, chunk_len);
                ctl->ram_received += chunk_len;
            }
            uint8_t out[4];
            wr_u32_le(out, ctl->ram_received);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_RAM_COMMIT_RUN: {
            /* [expected_crc32:4][argc:1][args...] */
            if (!ctl->ram_active || !ctl->ram_buf || payload_len < 5u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            if (!check_auth(ctl, cmd, ctl->ram_module_id)) return deny_auth(ctl, seq, cmd);
            if (ctl->ram_received != ctl->ram_expected) {
                abort_ram_session(ctl);
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t expected_crc = rd_u32_le(payload);
            const uint8_t argc = payload[4];
            Value args[ESPB_CTL_MAX_ARGS];
            memset(args, 0, sizeof(args));
            if (argc > 0u && !decode_args(payload + 5u, payload_len - 5u, argc, args, NULL)) {
                abort_ram_session(ctl);
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            EspbMgrMemorySpec spec;
            memset(&spec, 0, sizeof(spec));
            spec.module_id = ctl->ram_module_id;
            spec.module_version = ctl->ram_module_version;
            spec.expected_crc32 = expected_crc;
            spec.role = ctl->ram_role;
            spec.exec_policy = ctl->ram_exec_policy;
            memcpy(spec.depends_on, ctl->ram_depends_on, sizeof(spec.depends_on));
            spec.entry_name = ctl->ram_entry_name;
            spec.deinit_name = ctl->ram_deinit_name;
            spec.data = ctl->ram_buf;
            spec.size = ctl->ram_expected;

            Value result = {0};
            const EspbResult res = espb_mgr_run_memory(mgr, &spec, args, argc, &result);
            abort_ram_session(ctl);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint8_t out[8];
            wr_u64_le(out, result.u64);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_RAM_ABORT: {
            const uint32_t abort_id = ctl->ram_active ? ctl->ram_module_id : 0u;
            if (!check_auth(ctl, cmd, abort_id)) return deny_auth(ctl, seq, cmd);
            abort_ram_session(ctl);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, NULL, 0u);
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_UPSERT: {
            /* Wire layout matches packed EspbMgrManifestEntry (100 bytes, LE) */
            _Static_assert(sizeof(EspbMgrManifestEntry) == 100u,
                           "EspbMgrManifestEntry wire size must be 100 bytes");
            if (payload_len < sizeof(EspbMgrManifestEntry)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            EspbMgrManifestEntry me;
            memcpy(&me, payload, sizeof(me));
            if (!check_auth(ctl, cmd, me.module_id)) return deny_auth(ctl, seq, cmd);
            me.entry_name[ESPB_MGR_NAME_LEN - 1u] = '\0';
            me.deinit_name[ESPB_MGR_NAME_LEN - 1u] = '\0';
            const EspbResult res = espb_mgr_upsert_entry(mgr, &me);
            const uint8_t st = map_espb_result(res);
            send_resp(ctl, seq, cmd, st, NULL, 0u);
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_SET_FLAGS: {
            /* [module_id:4][set_mask:1][clear_mask:1] */
            if (payload_len < 6u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const EspbResult res = espb_mgr_set_module_flags(
                mgr, mod_id, payload[4], payload[5]);
            const uint8_t st = map_espb_result(res);
            send_resp(ctl, seq, cmd, st, NULL, 0u);
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_REMOVE: {
            /* [module_id:4][remove_flags:1] */
            if (payload_len < 5u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const uint8_t rf = payload[4];
            const bool rm_aot = (rf & ESPB_CTL_REMOVE_AOT_CACHE) != 0u;
            const uint32_t tf = ((rf & ESPB_CTL_REMOVE_CASCADE) != 0u) ? ESPB_MGR_TRANS_CASCADE : 0u;
            const EspbResult res = espb_mgr_remove_module_ex(mgr, mod_id, rm_aot, tf);
            const uint8_t st = map_stop_or_remove_result(mgr, mod_id, res);
            send_resp(ctl, seq, cmd, st, NULL, 0u);
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_START: {
            /* [module_id:4][argc:1][args...] */
            if (payload_len < 5u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const uint8_t argc = payload[4];
            Value args[ESPB_CTL_MAX_ARGS];
            memset(args, 0, sizeof(args));
            if (argc > 0u && !decode_args(payload + 5u, payload_len - 5u, argc, args, NULL)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            Value result = {0};
            const EspbResult res = espb_mgr_run_module(mgr, mod_id, args, argc, &result);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint8_t out[8];
            wr_u64_le(out, result.u64);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_STOP: {
            /* [module_id:4][trans_flags:4] */
            if (payload_len < 4u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const uint32_t tf = (payload_len >= 8u) ? rd_u32_le(payload + 4u) : 0u;
            const EspbResult res = espb_mgr_stop_module_ex(mgr, mod_id, tf);
            const uint8_t st = map_stop_or_remove_result(mgr, mod_id, res);
            send_resp(ctl, seq, cmd, st, NULL, 0u);
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_STOP_ALL: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            const EspbResult res = espb_mgr_stop_all(mgr);
            const uint8_t st = map_espb_result(res);
            send_resp(ctl, seq, cmd, st, NULL, 0u);
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_SWITCH: {
            /* [old_id:4][new_id:4][trans_flags:4][argc:1][args...] */
            if (payload_len < 13u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t old_id = rd_u32_le(payload + 0u);
            const uint32_t new_id = rd_u32_le(payload + 4u);
            const uint32_t tf = rd_u32_le(payload + 8u);
            const uint8_t argc = payload[12];
            if (old_id != 0u && old_id != new_id && !check_auth(ctl, cmd, old_id)) {
                return deny_auth(ctl, seq, cmd);
            }
            if (!check_auth(ctl, cmd, new_id)) {
                return deny_auth(ctl, seq, cmd);
            }
            Value args[ESPB_CTL_MAX_ARGS];
            memset(args, 0, sizeof(args));
            if (argc > 0u && !decode_args(payload + 13u, payload_len - 13u, argc, args, NULL)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            Value result = {0};
            EspbMgrTransReport report;
            const EspbResult res = espb_mgr_switch_module_ex(
                mgr, old_id, new_id, tf, args, argc, &result, &report);
            if (res != ESPB_OK) {
                const uint32_t err_mod = (report.failed_module_id != 0u) ? report.failed_module_id : old_id;
                const uint8_t st = map_stop_or_remove_result(mgr, err_mod, res);
                return send_trans_error(ctl, seq, cmd, st, &report);
            }
            uint8_t out[8];
            wr_u64_le(out, result.u64);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_ACTIVATE_SET: {
            /* [trans_flags:4][count:1][ids:count*4] */
            if (payload_len < 5u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t tf = rd_u32_le(payload);
            const uint8_t cnt = payload[4];
            if (cnt > ESPB_MGR_MAX_ACTIVE_SLOTS || payload_len < (uint16_t)(5u + (uint16_t)cnt * 4u)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            uint32_t ids[ESPB_MGR_MAX_ACTIVE_SLOTS];
            for (uint8_t i = 0u; i < cnt; ++i) {
                ids[i] = rd_u32_le(payload + 5u + (size_t)i * 4u);
            }
            if ((cnt == 0u || (tf & ESPB_MGR_TRANS_STOP_OTHERS) != 0u) && !check_auth(ctl, cmd, 0u)) {
                return deny_auth(ctl, seq, cmd);
            }
            for (uint8_t i = 0u; i < cnt; ++i) {
                if (!check_auth(ctl, cmd, ids[i])) {
                    return deny_auth(ctl, seq, cmd);
                }
            }
            uint32_t started = 0u, stopped = 0u;
            EspbMgrTransReport report;
            const EspbResult res = espb_mgr_activate_set_ex(
                mgr, ids, cnt, tf, &started, &stopped, &report);
            if (res != ESPB_OK) {
                const uint32_t err_mod = report.failed_module_id;
                const uint8_t st = map_stop_or_remove_result(mgr, err_mod, res);
                return send_trans_error(ctl, seq, cmd, st, &report);
            }
            uint8_t out[8];
            wr_u32_le(out + 0u, started);
            wr_u32_le(out + 4u, stopped);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_RUN_SEQUENCE: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            uint32_t executed = 0u;
            const EspbResult res = espb_mgr_run_sequence(mgr, &executed);
            uint8_t out[4];
            wr_u32_le(out, executed);
            const uint8_t st = map_espb_result(res);
            send_resp(ctl, seq, cmd, st, out, sizeof(out));
            return (EspbCtlStatus)st;
        }

        case ESPB_CTL_CMD_CALL_EXPORT: {
            /* [module_id:4][name_len:1][name...][argc:1][args...] */
            if (payload_len < 6u) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            const uint32_t mod_id = rd_u32_le(payload);
            if (!check_auth(ctl, cmd, mod_id)) return deny_auth(ctl, seq, cmd);
            const uint8_t name_len = payload[4];
            if (name_len == 0u || name_len >= ESPB_MGR_NAME_LEN ||
                payload_len < (uint16_t)(6u + name_len)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            char func_name[ESPB_MGR_NAME_LEN];
            memcpy(func_name, payload + 5u, name_len);
            func_name[name_len] = '\0';
            const uint8_t argc = payload[5u + name_len];
            Value args[ESPB_CTL_MAX_ARGS];
            memset(args, 0, sizeof(args));
            if (argc > 0u &&
                !decode_args(payload + 6u + name_len, payload_len - (6u + name_len), argc, args, NULL)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
                return ESPB_CTL_ERR_INVALID;
            }
            Value result = {0};
            const EspbResult res = espb_mgr_call_export(mgr, mod_id, func_name, args, argc, &result);
            if (res != ESPB_OK) {
                const uint8_t st = map_espb_result(res);
                send_resp(ctl, seq, cmd, st, NULL, 0u);
                return (EspbCtlStatus)st;
            }
            uint8_t out[8];
            wr_u64_le(out, result.u64);
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, out, sizeof(out));
            return ESPB_CTL_OK;
        }

        case ESPB_CTL_CMD_REBOOT: {
            if (!check_auth(ctl, cmd, 0u)) return deny_auth(ctl, seq, cmd);
            if (!ctl->cfg.reboot) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_UNSUPPORTED, NULL, 0u);
                return ESPB_CTL_ERR_UNSUPPORTED;
            }
            /* Schedule first, then stage the response. The callback must defer
             * the actual restart long enough for the transport to send this ACK. */
            if (!ctl->cfg.reboot(ctl->cfg.reboot_ctx)) {
                send_resp(ctl, seq, cmd, ESPB_CTL_ERR_RUNTIME, NULL, 0u);
                return ESPB_CTL_ERR_RUNTIME;
            }
            send_resp(ctl, seq, cmd, ESPB_CTL_OK, NULL, 0u);
            return ESPB_CTL_OK;
        }

        default:
            send_resp(ctl, seq, cmd, ESPB_CTL_ERR_UNSUPPORTED, NULL, 0u);
            return ESPB_CTL_ERR_UNSUPPORTED;
    }
}

EspbResult espb_mgr_ctl_init(EspbMgrCtl *ctl, const EspbMgrCtlConfig *cfg) {
    if (!ctl || !cfg || !cfg->mgr || !cfg->send) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(ctl, 0, sizeof(*ctl));
    ctl->cfg = *cfg;
    if (ctl->cfg.max_frame_size == 0u) {
        ctl->cfg.max_frame_size = (uint32_t)CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE;
    }
    if (ctl->cfg.max_frame_size < 128u || ctl->cfg.max_frame_size > 16384u) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    if (ctl->cfg.max_ram_size == 0u) {
        ctl->cfg.max_ram_size = (uint32_t)CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE;
    }
    const size_t buf_sz = (size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)ctl->cfg.max_frame_size;
    ctl->rx_buf = (uint8_t *)malloc(buf_sz);
    ctl->tx_buf = (uint8_t *)malloc(buf_sz);
    if (!ctl->rx_buf || !ctl->tx_buf) {
        free(ctl->rx_buf);
        free(ctl->tx_buf);
        memset(ctl, 0, sizeof(*ctl));
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    ctl->rx_cap = buf_sz;
    ctl->tx_cap = buf_sz;
    ctl->initialized = true;
    return ESPB_OK;
}

void espb_mgr_ctl_reset_session(EspbMgrCtl *ctl) {
    if (!ctl || !ctl->initialized) {
        return;
    }
    abort_flash_session(ctl);
    abort_ram_session(ctl);
    ctl->rx_len = 0u;
}

void espb_mgr_ctl_deinit(EspbMgrCtl *ctl) {
    if (!ctl) {
        return;
    }
    if (ctl->initialized) {
        espb_mgr_ctl_reset_session(ctl);
    }
    free(ctl->rx_buf);
    free(ctl->tx_buf);
    memset(ctl, 0, sizeof(*ctl));
}

static EspbCtlStatus espb_mgr_ctl_handle_frame_impl(EspbMgrCtl *ctl, const uint8_t *frame, size_t len) {
    if (!ctl || !ctl->initialized || !frame || len < ESPB_CTL_FRAME_OVERHEAD) {
        return ESPB_CTL_ERR_INVALID;
    }
    if (frame[0] != ESPB_CTL_MAGIC_0 || frame[1] != ESPB_CTL_MAGIC_1 ||
        frame[2] != ESPB_CTL_PROTO_VERSION || frame[3] != ESPB_CTL_TYPE_REQ) {
        return ESPB_CTL_ERR_BAD_MAGIC;
    }
    const uint16_t seq = rd_u16_le(frame + 4u);
    const uint8_t cmd = frame[6];
    const uint8_t flags = frame[7];
    const uint16_t payload_len = rd_u16_le(frame + 8u);
    if (payload_len > ctl->cfg.max_frame_size ||
        len != (size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)payload_len) {
        send_resp(ctl, seq, cmd, ESPB_CTL_ERR_INVALID, NULL, 0u);
        return ESPB_CTL_ERR_INVALID;
    }
    const uint32_t expected_crc = rd_u32_le(frame + ESPB_CTL_HEADER_SIZE + payload_len);
    const uint32_t actual_crc = espb_blob_calc_bytes_crc32(
        frame, (size_t)ESPB_CTL_HEADER_SIZE + (size_t)payload_len);
    if (expected_crc != actual_crc) {
        send_resp(ctl, seq, cmd, ESPB_CTL_ERR_CRC, NULL, 0u);
        return ESPB_CTL_ERR_CRC;
    }
    return dispatch_cmd(ctl, seq, cmd, flags, frame + ESPB_CTL_HEADER_SIZE, payload_len);
}

#if defined(CONFIG_ESPB_DEMO_LONG_CTL_WDT_GUARD) && CONFIG_ESPB_DEMO_LONG_CTL_WDT_GUARD
EspbCtlStatus espb_mgr_ctl_handle_frame(EspbMgrCtl *ctl, const uint8_t *frame, size_t len) {
    const bool long_running = frame && len > 6u &&
        frame[0] == ESPB_CTL_MAGIC_0 && frame[1] == ESPB_CTL_MAGIC_1 &&
        frame[2] == ESPB_CTL_PROTO_VERSION && frame[3] == ESPB_CTL_TYPE_REQ &&
        (frame[6] == ESPB_CTL_CMD_START || frame[6] == ESPB_CTL_CMD_REMOVE);
    if (!long_running) {
        return espb_mgr_ctl_handle_frame_impl(ctl, frame, len);
    }

    const UBaseType_t previous_priority = uxTaskPriorityGet(NULL);
    if (previous_priority > tskIDLE_PRIORITY) {
        vTaskPrioritySet(NULL, tskIDLE_PRIORITY);
        taskYIELD();
    }

    const EspbCtlStatus result = espb_mgr_ctl_handle_frame_impl(ctl, frame, len);

    if (previous_priority > tskIDLE_PRIORITY) {
        vTaskPrioritySet(NULL, previous_priority);
    }
    return result;
}
#else
EspbCtlStatus espb_mgr_ctl_handle_frame(EspbMgrCtl *ctl, const uint8_t *frame, size_t len) {
    return espb_mgr_ctl_handle_frame_impl(ctl, frame, len);
}
#endif

void espb_mgr_ctl_feed(EspbMgrCtl *ctl, const uint8_t *data, size_t len) {
    if (!ctl || !ctl->initialized || !data || len == 0u) {
        return;
    }
    size_t pos = 0u;
    while (pos < len) {
        /* Hunt for 'E','C' sync bytes before filling header. */
        if (ctl->rx_len == 0u) {
            if (data[pos] != ESPB_CTL_MAGIC_0) {
                pos++;
                continue;
            }
            ctl->rx_buf[ctl->rx_len++] = data[pos++];
            continue;
        }
        if (ctl->rx_len == 1u) {
            if (data[pos] != ESPB_CTL_MAGIC_1) {
                ctl->rx_len = (data[pos] == ESPB_CTL_MAGIC_0) ? 1u : 0u;
                pos++;
                continue;
            }
            ctl->rx_buf[ctl->rx_len++] = data[pos++];
            continue;
        }

        /* Read until we have the 10-byte header. */
        if (ctl->rx_len < ESPB_CTL_HEADER_SIZE) {
            size_t need = ESPB_CTL_HEADER_SIZE - ctl->rx_len;
            size_t avail = len - pos;
            size_t take = (avail < need) ? avail : need;
            memcpy(ctl->rx_buf + ctl->rx_len, data + pos, take);
            ctl->rx_len += take;
            pos += take;
            if (ctl->rx_len < ESPB_CTL_HEADER_SIZE) {
                continue;
            }
            /* Validate header version/type/payload length immediately. */
            const uint16_t payload_len = rd_u16_le(ctl->rx_buf + 8u);
            if (ctl->rx_buf[2] != ESPB_CTL_PROTO_VERSION ||
                ctl->rx_buf[3] != ESPB_CTL_TYPE_REQ ||
                payload_len > ctl->cfg.max_frame_size) {
                ctl->rx_len = 0u;
                continue;
            }
        }

        const uint16_t payload_len = rd_u16_le(ctl->rx_buf + 8u);
        const size_t full_len = (size_t)ESPB_CTL_FRAME_OVERHEAD + (size_t)payload_len;
        size_t need = full_len - ctl->rx_len;
        size_t avail = len - pos;
        size_t take = (avail < need) ? avail : need;
        memcpy(ctl->rx_buf + ctl->rx_len, data + pos, take);
        ctl->rx_len += take;
        pos += take;

        if (ctl->rx_len == full_len) {
            (void)espb_mgr_ctl_handle_frame(ctl, ctl->rx_buf, full_len);
            ctl->rx_len = 0u;
        }
    }
}

#endif /* BLOB_STORE/AOT && CONFIG_ESPB_MGR_ENABLE_CTL */

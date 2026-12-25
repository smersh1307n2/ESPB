#include "espb_ctl_coap.h"

#if (defined(CONFIG_ESPB_CTL_COAP_ENABLE) && CONFIG_ESPB_CTL_COAP_ENABLE) &&     (defined(CONFIG_ESPB_MGR_ENABLE_CTL) && CONFIG_ESPB_MGR_ENABLE_CTL) &&     ((defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) ||      (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT))

#include "espb_coap_codec.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "espb_ctl_coap";

static int stage_send_cb(void *ctx, const uint8_t *data, size_t len) {
    EspbCtlCoapServer *srv = (EspbCtlCoapServer *)ctx;
    if (!srv || !srv->tx_stage || len > srv->tx_stage_cap) {
        return -1;
    }
    memcpy(srv->tx_stage, data, len);
    srv->tx_stage_len = len;
    return (int)len;
}

static const EspbCtlCoapDedupEntry *dedup_lookup(const EspbCtlCoapServer *srv,
                                                 uint32_t ip,
                                                 uint16_t port,
                                                 uint16_t mid) {
    for (uint32_t i = 0u; i < ESPB_CTL_COAP_DEDUP_SLOTS; ++i) {
        const EspbCtlCoapDedupEntry *e = &srv->dedup[i];
        if (e->valid && e->peer_ip == ip && e->peer_port == port && e->message_id == mid) {
            return e;
        }
    }
    return NULL;
}

static void dedup_store(EspbCtlCoapServer *srv,
                        uint32_t ip,
                        uint16_t port,
                        uint16_t mid,
                        const uint8_t *data,
                        size_t len) {
    if (len > sizeof(srv->dedup[0].data)) {
        return;
    }
    EspbCtlCoapDedupEntry *e = &srv->dedup[srv->dedup_next % ESPB_CTL_COAP_DEDUP_SLOTS];
    srv->dedup_next++;
    e->valid = true;
    e->peer_ip = ip;
    e->peer_port = port;
    e->message_id = mid;
    e->len = len;
    memcpy(e->data, data, len);
}

static void coap_server_task(void *arg) {
    EspbCtlCoapServer *srv = (EspbCtlCoapServer *)arg;
    const size_t rx_cap = srv->ctl.cfg.max_frame_size + 128u;
    const size_t tx_cap = srv->ctl.cfg.max_frame_size + 64u;
    uint8_t *rx_buf = (uint8_t *)malloc(rx_cap);
    uint8_t *tx_buf = (uint8_t *)malloc(tx_cap);
    if (!rx_buf || !tx_buf) {
        ESP_LOGE(TAG, "OOM allocating CoAP UDP buffers");
        free(rx_buf);
        free(tx_buf);
        srv->running = false;
        srv->task = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "CoAP control server listening on UDP :%u /%s",
             (unsigned)srv->cfg.port, srv->uri_path);

    while (srv->running) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        const ssize_t n = recvfrom(srv->sock_fd, rx_buf, rx_cap, 0,
                                   (struct sockaddr *)&peer, &peer_len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            if (!srv->running) {
                break;
            }
            ESP_LOGW(TAG, "recvfrom error: errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        EspbCoapMessage req;
        if (!espb_coap_decode(rx_buf, (size_t)n, &req)) {
            continue;
        }
        if (req.type != ESPB_COAP_TYPE_CON && req.type != ESPB_COAP_TYPE_NON) {
            continue;
        }

        const uint8_t resp_type = (req.type == ESPB_COAP_TYPE_CON)
            ? ESPB_COAP_TYPE_ACK : ESPB_COAP_TYPE_NON;
        const uint32_t peer_ip = (uint32_t)peer.sin_addr.s_addr;
        const uint16_t peer_port = peer.sin_port;

        if (req.type == ESPB_COAP_TYPE_CON) {
            const EspbCtlCoapDedupEntry *cached = dedup_lookup(srv, peer_ip, peer_port, req.message_id);
            if (cached) {
                (void)sendto(srv->sock_fd, cached->data, cached->len, 0,
                             (struct sockaddr *)&peer, peer_len);
                continue;
            }
        }

        uint8_t resp_code = ESPB_COAP_CODE_CHANGED;
        const uint8_t *resp_payload = NULL;
        size_t resp_payload_len = 0u;

        if (req.has_unknown_critical_opt) {
            resp_code = ESPB_COAP_CODE_BAD_OPTION;
        } else if (req.code != ESPB_COAP_CODE_POST) {
            resp_code = ESPB_COAP_CODE_METHOD_NOT_ALLOWED;
        } else if (strcmp(req.uri_path, srv->uri_path) != 0) {
            resp_code = ESPB_COAP_CODE_NOT_FOUND;
        } else if ((req.has_content_format && req.content_format != ESPB_COAP_CF_OCTET_STREAM) ||
                   (!req.has_content_format && !srv->cfg.allow_unspecified_content_format)) {
            resp_code = ESPB_COAP_CODE_UNSUPPORTED_CF;
        } else if (!req.payload || req.payload_len == 0u) {
            resp_code = ESPB_COAP_CODE_BAD_REQUEST;
        } else {
            srv->tx_stage_len = 0u;
            (void)espb_mgr_ctl_handle_frame(&srv->ctl, req.payload, req.payload_len);
            if (srv->tx_stage_len > 0u) {
                resp_payload = srv->tx_stage;
                resp_payload_len = srv->tx_stage_len;
            } else {
                resp_code = ESPB_COAP_CODE_BAD_REQUEST;
            }
        }

        const size_t out_len = espb_coap_encode_response(
            resp_type, resp_code, req.message_id, req.token, req.token_len,
            resp_payload, resp_payload_len, tx_buf, tx_cap);
        if (out_len > 0u) {
            if (req.type == ESPB_COAP_TYPE_CON) {
                dedup_store(srv, peer_ip, peer_port, req.message_id, tx_buf, out_len);
            }
            (void)sendto(srv->sock_fd, tx_buf, out_len, 0,
                         (struct sockaddr *)&peer, peer_len);
        }
    }

    free(rx_buf);
    free(tx_buf);
    srv->task = NULL;
    vTaskDelete(NULL);
}

EspbResult espb_ctl_coap_start(EspbCtlCoapServer *srv, const EspbCtlCoapConfig *cfg) {
    if (!srv || !cfg || !cfg->mgr) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    memset(srv, 0, sizeof(*srv));
    srv->sock_fd = -1;
    srv->cfg = *cfg;
    if (srv->cfg.port == 0u) {
        srv->cfg.port = (uint16_t)CONFIG_ESPB_CTL_COAP_PORT;
    }
    const char *path = (cfg->uri_path && cfg->uri_path[0])
        ? cfg->uri_path : CONFIG_ESPB_CTL_COAP_URI_PATH;
    strncpy(srv->uri_path, path, sizeof(srv->uri_path) - 1u);

    EspbMgrCtlConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.mgr = cfg->mgr;
    ccfg.send = stage_send_cb;
    ccfg.send_ctx = srv;
    ccfg.auth = cfg->auth;
    ccfg.auth_ctx = cfg->auth_ctx;
    ccfg.auth_all = cfg->auth_all;
    ccfg.allow_unauthenticated = cfg->allow_unauthenticated;
    ccfg.reboot = cfg->reboot;
    ccfg.reboot_ctx = cfg->reboot_ctx;
    ccfg.max_frame_size = cfg->max_frame_size;
    ccfg.max_ram_size = cfg->max_ram_size;

    const EspbResult ir = espb_mgr_ctl_init(&srv->ctl, &ccfg);
    if (ir != ESPB_OK) {
        return ir;
    }
    srv->tx_stage_cap = srv->ctl.cfg.max_frame_size + ESPB_CTL_FRAME_OVERHEAD;
    srv->tx_stage = (uint8_t *)malloc(srv->tx_stage_cap);
    if (!srv->tx_stage) {
        espb_mgr_ctl_deinit(&srv->ctl);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        free(srv->tx_stage);
        srv->tx_stage = NULL;
        espb_mgr_ctl_deinit(&srv->ctl);
        return ESPB_ERR_INVALID_STATE;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(srv->cfg.port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind(:%u) failed: errno=%d", (unsigned)srv->cfg.port, errno);
        close(fd);
        free(srv->tx_stage);
        srv->tx_stage = NULL;
        espb_mgr_ctl_deinit(&srv->ctl);
        return ESPB_ERR_INVALID_STATE;
    }

    srv->sock_fd = fd;
    srv->running = true;
    const uint32_t stack = (cfg->task_stack_bytes != 0u)
        ? cfg->task_stack_bytes : (uint32_t)CONFIG_ESPB_CTL_COAP_TASK_STACK;
    const UBaseType_t prio = (cfg->task_priority != 0u)
        ? cfg->task_priority : (tskIDLE_PRIORITY + 3u);
    if (xTaskCreate(coap_server_task, "espb_coap", stack, srv, prio, &srv->task) != pdPASS) {
        srv->running = false;
        close(fd);
        srv->sock_fd = -1;
        free(srv->tx_stage);
        srv->tx_stage = NULL;
        espb_mgr_ctl_deinit(&srv->ctl);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    return ESPB_OK;
}

void espb_ctl_coap_stop(EspbCtlCoapServer *srv) {
    if (!srv) {
        return;
    }
    srv->running = false;
    while (srv->task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (srv->sock_fd >= 0) {
        close(srv->sock_fd);
        srv->sock_fd = -1;
    }
    free(srv->tx_stage);
    srv->tx_stage = NULL;
    srv->tx_stage_cap = 0u;
    srv->tx_stage_len = 0u;
    espb_mgr_ctl_deinit(&srv->ctl);
}

#endif /* CONFIG_ESPB_CTL_COAP_ENABLE && CONFIG_ESPB_MGR_ENABLE_CTL */

/*
 * espb_ctl_coap - Lightweight CoAP v1 UDP transport adapter for espb_mgr_ctl.
 *
 * Works identically over QEMU OpenETH (CONFIG_ETH_USE_OPENETH=y) and real
 * WiFi/Ethernet (CONFIG_ETH_USE_OPENETH=n). Uses a minimal built-in RFC 7252
 * codec over lwIP BSD sockets (no external libcoap dependency).
 */
#pragma once

#include "sdkconfig.h"
#include "espb_mgr_ctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#if (defined(CONFIG_ESPB_CTL_COAP_ENABLE) && CONFIG_ESPB_CTL_COAP_ENABLE) &&     (defined(CONFIG_ESPB_MGR_ENABLE_CTL) && CONFIG_ESPB_MGR_ENABLE_CTL) &&     ((defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) ||      (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT))

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_CTL_COAP_DEDUP_SLOTS 4u
/* RFC 7252 default EXCHANGE_LIFETIME: retain CON response IDs for 247 seconds. */
#define ESPB_CTL_COAP_EXCHANGE_LIFETIME_MS 247000u

typedef struct {
    EspbManager *mgr;
    uint16_t port;                  /* 0 -> CONFIG_ESPB_CTL_COAP_PORT (5683) */
    const char *uri_path;           /* NULL -> CONFIG_ESPB_CTL_COAP_URI_PATH ("ctl") */
    EspbMgrCtlAuthFn auth;          /* Required for mutating cmds unless allow_unauthenticated=true */
    void *auth_ctx;
    bool auth_all;
    bool allow_unauthenticated;     /* Explicit opt-in for isolated lab/QEMU tests only */
    bool allow_unspecified_content_format; /* false = require Content-Format: 42 (octet-stream) */
    EspbMgrCtlRebootFn reboot;      /* Optional hook for ESPB_CTL_CMD_REBOOT (0x47) */
    void *reboot_ctx;
    uint32_t max_frame_size;        /* 0 -> CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE */
    uint32_t max_ram_size;          /* 0 -> CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE */
    uint32_t task_stack_bytes;      /* 0 -> CONFIG_ESPB_CTL_COAP_TASK_STACK */
    UBaseType_t task_priority;      /* 0 -> tskIDLE_PRIORITY + 3 */
} EspbCtlCoapConfig;

typedef struct {
    bool valid;
    uint32_t peer_ip;
    uint16_t peer_port;
    uint16_t message_id;
    uint8_t token_len;
    uint8_t token[8u];
    TickType_t stored_at_ticks;
    size_t len;
    uint8_t data[CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE + 32u];
} EspbCtlCoapDedupEntry;

typedef struct {
    EspbMgrCtl ctl;
    EspbCtlCoapConfig cfg;
    char uri_path[64];
    int sock_fd;
    TaskHandle_t task;
    SemaphoreHandle_t task_done;
    bool running;
    uint8_t *tx_stage;
    size_t tx_stage_cap;
    size_t tx_stage_len;
    EspbCtlCoapDedupEntry dedup[ESPB_CTL_COAP_DEDUP_SLOTS];
    uint32_t dedup_next;
} EspbCtlCoapServer;

EspbResult espb_ctl_coap_start(EspbCtlCoapServer *srv, const EspbCtlCoapConfig *cfg);
void espb_ctl_coap_stop(EspbCtlCoapServer *srv);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_ESPB_CTL_COAP_ENABLE && CONFIG_ESPB_MGR_ENABLE_CTL */

/*
 * espb_mgr_ctl - Transport-agnostic compact binary control protocol for EspbManager.
 *
 * Zero dependencies on WiFi, BLE, lwIP, or UART. Feed raw bytes from any stream
 * via espb_mgr_ctl_feed(), or pass complete datagrams via espb_mgr_ctl_handle_frame().
 * Compiled only when CONFIG_ESPB_MGR_ENABLE_CTL=y (and BLOB_STORE or AOT is enabled).
 */
#pragma once

#include "espb_manager.h"

#if ((defined(CONFIG_ESPB_ENABLE_BLOB_STORE) && CONFIG_ESPB_ENABLE_BLOB_STORE) || \
     (defined(CONFIG_ESPB_ENABLE_AOT) && CONFIG_ESPB_ENABLE_AOT)) && \
    (defined(CONFIG_ESPB_MGR_ENABLE_CTL) && CONFIG_ESPB_MGR_ENABLE_CTL)

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_CTL_MAGIC_0            0x45u /* 'E' */
#define ESPB_CTL_MAGIC_1            0x43u /* 'C' */
#define ESPB_CTL_PROTO_VERSION      1u
#define ESPB_CTL_HEADER_SIZE        10u
#define ESPB_CTL_CRC_SIZE           4u
#define ESPB_CTL_FRAME_OVERHEAD     (ESPB_CTL_HEADER_SIZE + ESPB_CTL_CRC_SIZE) /* 14 B */
#define ESPB_CTL_MAX_ARGS           8u

#ifndef CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE
#define CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE 1024u
#endif
#ifndef CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE
#define CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE 32768u
#endif

typedef enum {
    ESPB_CTL_TYPE_REQ  = 1,
    ESPB_CTL_TYPE_RESP = 2,
    ESPB_CTL_TYPE_EVT  = 3,
} EspbCtlFrameType;

typedef enum {
    ESPB_CTL_CMD_PING           = 0x01,
    ESPB_CTL_CMD_CAPS           = 0x02,
    ESPB_CTL_CMD_STATUS         = 0x03,
    ESPB_CTL_CMD_LIST           = 0x04,

    ESPB_CTL_CMD_UPLOAD_BEGIN   = 0x10,
    ESPB_CTL_CMD_UPLOAD_CHUNK   = 0x11,
    ESPB_CTL_CMD_UPLOAD_COMMIT  = 0x12,
    ESPB_CTL_CMD_UPLOAD_ABORT   = 0x13,

    ESPB_CTL_CMD_RAM_BEGIN      = 0x20,
    ESPB_CTL_CMD_RAM_CHUNK      = 0x21,
    ESPB_CTL_CMD_RAM_COMMIT_RUN = 0x22,
    ESPB_CTL_CMD_RAM_ABORT      = 0x23,

    ESPB_CTL_CMD_UPSERT         = 0x30,
    ESPB_CTL_CMD_SET_FLAGS      = 0x31,
    ESPB_CTL_CMD_REMOVE         = 0x32,

    ESPB_CTL_CMD_START          = 0x40,
    ESPB_CTL_CMD_STOP           = 0x41,
    ESPB_CTL_CMD_STOP_ALL       = 0x42,
    ESPB_CTL_CMD_SWITCH         = 0x43,
    ESPB_CTL_CMD_ACTIVATE_SET   = 0x44,
    ESPB_CTL_CMD_RUN_SEQUENCE   = 0x45,
    ESPB_CTL_CMD_CALL_EXPORT    = 0x46,
    ESPB_CTL_CMD_REBOOT         = 0x47,
} EspbCtlCmd;

typedef enum {
    ESPB_CTL_OK                = 0x00,
    ESPB_CTL_ERR_INVALID       = 0x01,
    ESPB_CTL_ERR_UNSUPPORTED   = 0x02,
    ESPB_CTL_ERR_UNAUTHORIZED  = 0x03,
    ESPB_CTL_ERR_NOT_FOUND     = 0x04,
    ESPB_CTL_ERR_BUSY_REFCOUNT = 0x05,
    ESPB_CTL_ERR_BUSY_STATE    = 0x06,
    ESPB_CTL_ERR_NO_SPACE      = 0x07,
    ESPB_CTL_ERR_NO_MEM        = 0x08,
    ESPB_CTL_ERR_CRC           = 0x09,
    ESPB_CTL_ERR_BAD_MAGIC     = 0x0A,
    ESPB_CTL_ERR_RUNTIME         = 0x0B,
    ESPB_CTL_ERR_OVERFLOW        = 0x0C,
    ESPB_CTL_ERR_ROLLBACK_FAILED = 0x0D,
} EspbCtlStatus;

typedef enum {
    ESPB_CTL_ARG_I32 = 1,
    ESPB_CTL_ARG_I64 = 2,
    ESPB_CTL_ARG_U32 = 3,
    ESPB_CTL_ARG_U64 = 4,
    ESPB_CTL_ARG_F32 = 5,
    ESPB_CTL_ARG_F64 = 6,
} EspbCtlArgType;

typedef enum {
    ESPB_CTL_REMOVE_AOT_CACHE = (1u << 0),
    ESPB_CTL_REMOVE_CASCADE   = (1u << 1),
} EspbCtlRemoveFlags;

typedef enum {
    ESPB_CTL_SESSION_IDLE      = 0,
    ESPB_CTL_SESSION_FLASH_UP  = 1,
    ESPB_CTL_SESSION_RAM_UP    = 2,
} EspbCtlSessionState;

typedef int (*EspbMgrCtlSendFn)(void *ctx, const uint8_t *data, size_t len);
typedef bool (*EspbMgrCtlAuthFn)(void *ctx, uint8_t cmd, uint32_t module_id);
/* Invoked after ESPB_CTL_OK is sent/staged; schedule esp_restart() asynchronously for CoAP/UDP ACK delivery. */
typedef void (*EspbMgrCtlRebootFn)(void *ctx);

typedef struct {
    EspbManager *mgr;
    EspbMgrCtlSendFn send;
    void *send_ctx;
    EspbMgrCtlAuthFn auth;      /* Required for mutating commands unless allow_unauthenticated=true */
    void *auth_ctx;
    bool auth_all;              /* true = check auth even for read-only commands */
    bool allow_unauthenticated; /* Explicit opt-in for local/trusted links when auth == NULL */
    uint32_t max_frame_size;    /* 0 -> CONFIG_ESPB_MGR_CTL_MAX_FRAME_SIZE */
    uint32_t max_ram_size;      /* 0 -> CONFIG_ESPB_MGR_CTL_MAX_RAM_MODULE_SIZE */
    EspbMgrCtlRebootFn reboot;  /* Optional hook for ESPB_CTL_CMD_REBOOT (0x47) */
    void *reboot_ctx;
} EspbMgrCtlConfig;

typedef struct {
    EspbMgrCtlConfig cfg;
    uint8_t *rx_buf;
    size_t rx_cap;
    size_t rx_len;
    uint8_t *tx_buf;
    size_t tx_cap;

    /* Active Flash upload session */
    EspbMgrUpload flash_upload;
    uint32_t flash_module_id;
    uint32_t flash_received;
    uint32_t flash_expected;

    /* Active RAM upload session */
    bool ram_active;
    uint32_t ram_module_id;
    uint32_t ram_module_version;
    uint8_t ram_role;
    uint8_t ram_exec_policy;
    uint32_t ram_depends_on[ESPB_MGR_MAX_DEPS];
    char ram_entry_name[ESPB_MGR_NAME_LEN];
    char ram_deinit_name[ESPB_MGR_NAME_LEN];
    uint8_t *ram_buf;
    uint32_t ram_expected;
    uint32_t ram_received;

    bool initialized;
} EspbMgrCtl;

EspbResult espb_mgr_ctl_init(EspbMgrCtl *ctl, const EspbMgrCtlConfig *cfg);
void espb_mgr_ctl_deinit(EspbMgrCtl *ctl);

/* Abort any in-progress Flash/RAM upload and clear RX assembly buffer (call on disconnect). */
void espb_mgr_ctl_reset_session(EspbMgrCtl *ctl);

/* Feed arbitrary byte chunks from a stream transport (BLE/UART/TCP). */
void espb_mgr_ctl_feed(EspbMgrCtl *ctl, const uint8_t *data, size_t len);

/* Process a single complete datagram frame (ESP-NOW/WebSocket/UDP). */
EspbCtlStatus espb_mgr_ctl_handle_frame(EspbMgrCtl *ctl, const uint8_t *frame, size_t len);

/* Helper for tests/hosts: encode a complete binary frame with CRC32 trailer. */
size_t espb_mgr_ctl_encode_frame(uint8_t type,
                                 uint16_t seq,
                                 uint8_t cmd,
                                 uint8_t flags,
                                 const uint8_t *payload,
                                 uint16_t payload_len,
                                 uint8_t *out_frame,
                                 size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* BLOB_STORE/AOT && CONFIG_ESPB_MGR_ENABLE_CTL */

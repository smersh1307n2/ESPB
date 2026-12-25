/*
 * Minimal RFC 7252 CoAP v1 wire codec (zero external dependencies).
 * Shared by ESP32 lwIP adapter (espb_ctl_coap.c) and host ASan/UBSan tests.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPB_COAP_VERSION           1u
#define ESPB_COAP_MAX_TOKEN_LEN     8u
#define ESPB_COAP_MAX_URI_PATH      64u
#define ESPB_COAP_OPT_URI_PATH      11u
#define ESPB_COAP_OPT_CONTENT_FMT   12u
#define ESPB_COAP_OPT_SIZE1         60u
#define ESPB_COAP_CF_OCTET_STREAM   42u

typedef enum {
    ESPB_COAP_TYPE_CON = 0,
    ESPB_COAP_TYPE_NON = 1,
    ESPB_COAP_TYPE_ACK = 2,
    ESPB_COAP_TYPE_RST = 3,
} EspbCoapType;

#define ESPB_COAP_CODE(cls, detail) ((uint8_t)(((cls) << 5) | (detail)))
#define ESPB_COAP_CODE_EMPTY                ESPB_COAP_CODE(0u, 0u)
#define ESPB_COAP_CODE_GET                  ESPB_COAP_CODE(0u, 1u)
#define ESPB_COAP_CODE_POST                 ESPB_COAP_CODE(0u, 2u)
#define ESPB_COAP_CODE_PUT                  ESPB_COAP_CODE(0u, 3u)
#define ESPB_COAP_CODE_DELETE               ESPB_COAP_CODE(0u, 4u)
#define ESPB_COAP_CODE_CHANGED              ESPB_COAP_CODE(2u, 4u)
#define ESPB_COAP_CODE_CONTENT              ESPB_COAP_CODE(2u, 5u)
#define ESPB_COAP_CODE_BAD_REQUEST          ESPB_COAP_CODE(4u, 0u)
#define ESPB_COAP_CODE_BAD_OPTION           ESPB_COAP_CODE(4u, 2u)
#define ESPB_COAP_CODE_NOT_FOUND            ESPB_COAP_CODE(4u, 4u)
#define ESPB_COAP_CODE_METHOD_NOT_ALLOWED   ESPB_COAP_CODE(4u, 5u)
#define ESPB_COAP_CODE_UNSUPPORTED_CF       ESPB_COAP_CODE(4u, 15u)
#define ESPB_COAP_CODE_INTERNAL_ERROR       ESPB_COAP_CODE(5u, 0u)

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t message_id;
    uint8_t  token_len;
    uint8_t  token[ESPB_COAP_MAX_TOKEN_LEN];
    char     uri_path[ESPB_COAP_MAX_URI_PATH];
    bool     has_content_format;
    uint16_t content_format;
    bool     has_unknown_critical_opt;
    uint16_t unknown_critical_opt;
    const uint8_t *payload;
    size_t   payload_len;
} EspbCoapMessage;

/* Decode a raw CoAP v1 UDP datagram. Returns false if malformed or unsupported version/token len. */
bool espb_coap_decode(const uint8_t *buf, size_t len, EspbCoapMessage *out_msg);

/* Encode a CoAP v1 response (adds Content-Format: application/octet-stream when payload_len > 0).
 * Returns encoded byte length, or 0 if out_cap is insufficient or args invalid. */
size_t espb_coap_encode_response(uint8_t type,
                                 uint8_t code,
                                 uint16_t message_id,
                                 const uint8_t *token,
                                 uint8_t token_len,
                                 const uint8_t *payload,
                                 size_t payload_len,
                                 uint8_t *out_buf,
                                 size_t out_cap);

#ifdef __cplusplus
}
#endif

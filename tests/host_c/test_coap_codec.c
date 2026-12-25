#include "espb_coap_codec.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    /* 1. Valid CON POST /ctl with Content-Format=42, 4-byte token and binary payload */
    const uint8_t req[] = {
        0x44, 0x02, 0x12, 0x34,             /* v1, CON, tkl=4, POST, mid=0x1234 */
        0xAA, 0xBB, 0xCC, 0xDD,             /* token */
        0xB3, 'c', 't', 'l',                /* Option 11 (Uri-Path) = "ctl" */
        0x11, 0x2A,                         /* Option 12 (Content-Format) = 42 */
        0xFF,                               /* payload marker */
        'E', 'C', 0x01, 0x02
    };
    EspbCoapMessage msg;
    assert(espb_coap_decode(req, sizeof(req), &msg));
    assert(msg.type == ESPB_COAP_TYPE_CON);
    assert(msg.code == ESPB_COAP_CODE_POST);
    assert(msg.message_id == 0x1234u);
    assert(msg.token_len == 4u && msg.token[0] == 0xAA && msg.token[3] == 0xDD);
    assert(strcmp(msg.uri_path, "ctl") == 0);
    assert(msg.has_content_format && msg.content_format == ESPB_COAP_CF_OCTET_STREAM);
    assert(!msg.has_unknown_critical_opt);
    assert(msg.payload_len == 4u && memcmp(msg.payload, "EC\x01\x02", 4u) == 0);

    /* 2. Multi-segment Uri-Path: /api/ctl + elective option 60 (Size1) ignored */
    const uint8_t req2[] = {
        0x40, 0x02, 0x00, 0x01,
        0xB3, 'a', 'p', 'i',
        0x03, 'c', 't', 'l',
        0xD1, 60 - 11 - 13, 0x10,           /* Option 60 (even/elective): Size1 = 16 */
        0xFF, 0x99
    };
    assert(espb_coap_decode(req2, sizeof(req2), &msg));
    assert(strcmp(msg.uri_path, "api/ctl") == 0);
    assert(!msg.has_content_format);
    assert(!msg.has_unknown_critical_opt);
    assert(msg.payload_len == 1u && msg.payload[0] == 0x99);

    /* 3. Unknown critical option (e.g., option 15) flagged cleanly for 4.02 Bad Option */
    const uint8_t req_crit[] = {
        0x40, 0x02, 0x00, 0x02,
        0xB3, 'c', 't', 'l',
        0x11, 0x2A,                         /* Content-Format = 42 */
        0x31, 0x00,                         /* Option 15 (odd/critical) */
        0xFF, 0x55
    };
    assert(espb_coap_decode(req_crit, sizeof(req_crit), &msg));
    assert(msg.has_unknown_critical_opt && msg.unknown_critical_opt == 15u);
    assert(msg.has_content_format && msg.content_format == 42u);

    /* 4. Content-Format 2-byte value (65000) and duplicate/oversized CF rejection */
    const uint8_t req_cf2[] = {
        0x40, 0x02, 0x00, 0x03,
        0xC2, 0xFD, 0xE8,                   /* Option 12, len 2, val 65000 */
        0xFF, 0x11
    };
    assert(espb_coap_decode(req_cf2, sizeof(req_cf2), &msg));
    assert(msg.has_content_format && msg.content_format == 65000u);

    const uint8_t bad_cf_len[] = { 0x40, 0x02, 0x00, 0x04, 0xC3, 0, 0, 1 };
    const uint8_t dup_cf[]     = { 0x40, 0x02, 0x00, 0x05, 0xC1, 42, 0x01, 42 };
    assert(!espb_coap_decode(bad_cf_len, sizeof(bad_cf_len), &msg));
    assert(!espb_coap_decode(dup_cf, sizeof(dup_cf), &msg));

    /* 5. Round-trip piggybacked ACK response with Content-Format=42 */
    const uint8_t resp_pl[] = { 'E', 'C', 1, 2, 0, 0, 1, 0, 1, 0, 0 };
    uint8_t out[64];
    const size_t n = espb_coap_encode_response(
        ESPB_COAP_TYPE_ACK, ESPB_COAP_CODE_CHANGED, 0x1234u,
        msg.token, msg.token_len, resp_pl, sizeof(resp_pl), out, sizeof(out));
    assert(n > 0u);
    assert(espb_coap_decode(out, n, &msg));
    assert(msg.type == ESPB_COAP_TYPE_ACK);
    assert(msg.code == ESPB_COAP_CODE_CHANGED);
    assert(msg.message_id == 0x1234u);
    assert(msg.has_content_format && msg.content_format == 42u);
    assert(msg.payload_len == sizeof(resp_pl));
    assert(memcmp(msg.payload, resp_pl, sizeof(resp_pl)) == 0);

    /* 6. Reject malformed packets (bad version, dangling 0xFF, truncated option, tkl > 8) */
    const uint8_t bad_ver[] = { 0x80, 0x02, 0x00, 0x01 };
    const uint8_t bad_tkl[] = { 0x49, 0x02, 0x00, 0x01 };
    const uint8_t bad_mrk[] = { 0x40, 0x02, 0x00, 0x01, 0xFF };
    const uint8_t bad_opt[] = { 0x40, 0x02, 0x00, 0x01, 0xB5, 'c', 't' };
    assert(!espb_coap_decode(bad_ver, sizeof(bad_ver), &msg));
    assert(!espb_coap_decode(bad_tkl, sizeof(bad_tkl), &msg));
    assert(!espb_coap_decode(bad_mrk, sizeof(bad_mrk), &msg));
    assert(!espb_coap_decode(bad_opt, sizeof(bad_opt), &msg));
    assert(!espb_coap_decode(req, 3u, &msg));

    /* 7. Insufficient buffer returns 0 */
    assert(espb_coap_encode_response(
        ESPB_COAP_TYPE_ACK, ESPB_COAP_CODE_CHANGED, 1u, NULL, 0u,
        resp_pl, sizeof(resp_pl), out, 4u) == 0u);

    puts("COAP_CODEC_TEST=PASS");
    return 0;
}

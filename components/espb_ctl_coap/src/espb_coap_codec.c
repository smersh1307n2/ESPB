#include "espb_coap_codec.h"
#include <string.h>

static bool read_ext(const uint8_t *buf, size_t len, size_t *io_pos, uint8_t nibble, uint32_t *out) {
    if (nibble < 13u) {
        *out = nibble;
        return true;
    }
    if (nibble == 13u) {
        if (*io_pos + 1u > len) return false;
        *out = 13u + (uint32_t)buf[(*io_pos)++];
        return true;
    }
    if (nibble == 14u) {
        if (*io_pos + 2u > len) return false;
        const uint32_t hi = (uint32_t)buf[(*io_pos)++];
        const uint32_t lo = (uint32_t)buf[(*io_pos)++];
        *out = 269u + ((hi << 8) | lo);
        return true;
    }
    /* nibble == 15 is reserved (payload marker only for delta nibble). */
    return false;
}

bool espb_coap_decode(const uint8_t *buf, size_t len, EspbCoapMessage *out_msg) {
    if (!buf || !out_msg || len < 4u) {
        return false;
    }
    const uint8_t ver = (uint8_t)((buf[0] >> 6) & 0x03u);
    const uint8_t type = (uint8_t)((buf[0] >> 4) & 0x03u);
    const uint8_t tkl = (uint8_t)(buf[0] & 0x0Fu);
    if (ver != ESPB_COAP_VERSION || tkl > ESPB_COAP_MAX_TOKEN_LEN) {
        return false;
    }
    if (4u + (size_t)tkl > len) {
        return false;
    }
    memset(out_msg, 0, sizeof(*out_msg));
    out_msg->type = type;
    out_msg->code = buf[1];
    out_msg->message_id = (uint16_t)(((uint16_t)buf[2] << 8) | (uint16_t)buf[3]);
    out_msg->token_len = tkl;
    if (tkl > 0u) {
        memcpy(out_msg->token, buf + 4u, tkl);
    }

    size_t pos = 4u + (size_t)tkl;
    uint32_t opt_num = 0u;
    size_t path_len = 0u;
    while (pos < len) {
        const uint8_t b = buf[pos];
        if (b == 0xFFu) {
            pos++;
            /* RFC 7252 §3: payload marker MUST be followed by at least 1 byte. */
            if (pos >= len) {
                return false;
            }
            out_msg->payload = buf + pos;
            out_msg->payload_len = len - pos;
            break;
        }
        pos++;
        const uint8_t d_nib = (uint8_t)((b >> 4) & 0x0Fu);
        const uint8_t l_nib = (uint8_t)(b & 0x0Fu);
        uint32_t delta = 0u;
        uint32_t olen = 0u;
        if (!read_ext(buf, len, &pos, d_nib, &delta) ||
            !read_ext(buf, len, &pos, l_nib, &olen)) {
            return false;
        }
        if (pos + (size_t)olen > len || delta > (UINT32_MAX - opt_num)) {
            return false;
        }
        opt_num += delta;
        if (opt_num == ESPB_COAP_OPT_URI_PATH) {
            if (olen > 0u) {
                const size_t need_sep = (path_len > 0u) ? 1u : 0u;
                if (path_len + need_sep + (size_t)olen >= ESPB_COAP_MAX_URI_PATH) {
                    return false;
                }
                if (need_sep) {
                    out_msg->uri_path[path_len++] = '/';
                }
                memcpy(out_msg->uri_path + path_len, buf + pos, olen);
                path_len += olen;
                out_msg->uri_path[path_len] = '\0';
            }
        } else if (opt_num == ESPB_COAP_OPT_CONTENT_FMT) {
            /* RFC 7252 §5.10.3: Content-Format is a non-repeatable 0..2 byte uint. */
            if (olen > 2u || out_msg->has_content_format) {
                return false;
            }
            uint16_t cf = 0u;
            for (uint32_t i = 0u; i < olen; ++i) {
                cf = (uint16_t)((cf << 8) | (uint16_t)buf[pos + i]);
            }
            out_msg->has_content_format = true;
            out_msg->content_format = cf;
        } else if (opt_num == ESPB_COAP_OPT_SIZE1) {
            /* Elective option (safe to accept and ignore). */
        } else if ((opt_num & 1u) != 0u) {
            /* RFC 7252 §5.4.1: odd option numbers are Critical -> must reject 4.02 Bad Option. */
            if (!out_msg->has_unknown_critical_opt) {
                out_msg->has_unknown_critical_opt = true;
                out_msg->unknown_critical_opt = (opt_num <= UINT16_MAX) ? (uint16_t)opt_num : UINT16_MAX;
            }
        }
        pos += (size_t)olen;
    }
    return true;
}

size_t espb_coap_encode_response(uint8_t type,
                                 uint8_t code,
                                 uint16_t message_id,
                                 const uint8_t *token,
                                 uint8_t token_len,
                                 const uint8_t *payload,
                                 size_t payload_len,
                                 uint8_t *out_buf,
                                 size_t out_cap) {
    if (!out_buf || token_len > ESPB_COAP_MAX_TOKEN_LEN || (token_len > 0u && !token) ||
        (payload_len > 0u && !payload)) {
        return 0u;
    }
    const size_t opt_len = (payload_len > 0u) ? 2u : 0u; /* delta=12, len=1, val=42 */
    const size_t marker_len = (payload_len > 0u) ? 1u : 0u;
    const size_t total = 4u + (size_t)token_len + opt_len + marker_len + payload_len;
    if (out_cap < total) {
        return 0u;
    }
    out_buf[0] = (uint8_t)((ESPB_COAP_VERSION << 6) | ((type & 0x03u) << 4) | (token_len & 0x0Fu));
    out_buf[1] = code;
    out_buf[2] = (uint8_t)((message_id >> 8) & 0xFFu);
    out_buf[3] = (uint8_t)(message_id & 0xFFu);
    size_t pos = 4u;
    if (token_len > 0u) {
        memcpy(out_buf + pos, token, token_len);
        pos += token_len;
    }
    if (payload_len > 0u) {
        /* Option 12 (Content-Format), delta=12, length=1, value=42 (octet-stream) */
        out_buf[pos++] = (uint8_t)((ESPB_COAP_OPT_CONTENT_FMT << 4) | 1u);
        out_buf[pos++] = ESPB_COAP_CF_OCTET_STREAM;
        out_buf[pos++] = 0xFFu;
        memcpy(out_buf + pos, payload, payload_len);
        pos += payload_len;
    }
    return pos;
}

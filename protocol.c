#include "protocol.h"

#include <string.h>
#include "crc16.h"

int proto_encode_telemetry(const power_telemetry_t *t,
                           uint8_t *payload, size_t payload_cap, uint16_t *out_len)
{
    if (t == NULL || payload == NULL || out_len == NULL) {
        return PROTO_ERR_ARG;
    }
    if (payload_cap < 6u) {
        return PROTO_ERR_BUF_TOO_SMALL;
    }

    payload[0] = (uint8_t)((t->voltage_mv >> 8) & 0xFFu);
    payload[1] = (uint8_t)(t->voltage_mv & 0xFFu);
    payload[2] = (uint8_t)((t->current_ma >> 8) & 0xFFu);
    payload[3] = (uint8_t)(t->current_ma & 0xFFu);

    uint16_t raw = (uint16_t)t->temp_deci_c;
    payload[4] = (uint8_t)((raw >> 8) & 0xFFu);
    payload[5] = (uint8_t)(raw & 0xFFu);

    *out_len = 6u;
    return PROTO_OK;
}

int proto_decode_telemetry(const uint8_t *payload, uint16_t payload_len,
                           power_telemetry_t *out_t)
{
    if (payload == NULL || out_t == NULL) {
        return PROTO_ERR_ARG;
    }
    if (payload_len != 6u) {
        return PROTO_ERR_BAD_LEN;
    }

    out_t->voltage_mv = (uint16_t)(((uint16_t)payload[0] << 8) | (uint16_t)payload[1]);
    out_t->current_ma = (uint16_t)(((uint16_t)payload[2] << 8) | (uint16_t)payload[3]);

    uint16_t raw = (uint16_t)(((uint16_t)payload[4] << 8) | (uint16_t)payload[5]);
    out_t->temp_deci_c = (int16_t)raw;

    return PROTO_OK;
}

int proto_encode_frame(const proto_frame_t *frame,
                       uint8_t *out_buf, size_t out_cap, size_t *out_len)
{
    if (frame == NULL || out_buf == NULL || out_len == NULL) {
        return PROTO_ERR_ARG;
    }
    if (frame->len > PROTO_MAX_PAYLOAD) {
        return PROTO_ERR_BAD_LEN;
    }

    size_t total = (size_t)PROTO_OVERHEAD + frame->len;
    if (out_cap < total) {
        return PROTO_ERR_BUF_TOO_SMALL;
    }

    out_buf[0] = PROTO_SOF_0;
    out_buf[1] = PROTO_SOF_1;
    out_buf[2] = frame->version;
    out_buf[3] = frame->type;
    out_buf[4] = frame->seq;
    out_buf[5] = (uint8_t)((frame->len >> 8) & 0xFFu);
    out_buf[6] = (uint8_t)(frame->len & 0xFFu);

    if (frame->len > 0u) {
        memcpy(&out_buf[7], frame->payload, frame->len);
    }

    /* CRC-16/CCITT-FALSE covers VER..PAYLOAD (5 header bytes + payload length). */
    uint16_t crc = crc16_ccitt_false(&out_buf[2], 5u + frame->len);
    out_buf[7u + frame->len] = (uint8_t)((crc >> 8) & 0xFFu);
    out_buf[8u + frame->len] = (uint8_t)(crc & 0xFFu);

    *out_len = total;
    return PROTO_OK;
}

int proto_decode_frame(const uint8_t *in_buf, size_t in_len,
                       proto_frame_t *out_frame)
{
    if (in_buf == NULL || out_frame == NULL) {
        return PROTO_ERR_ARG;
    }
    if (in_len < PROTO_OVERHEAD) {
        return PROTO_ERR_BAD_LEN;
    }
    if (in_buf[0] != PROTO_SOF_0 || in_buf[1] != PROTO_SOF_1) {
        return PROTO_ERR_BAD_SOF;
    }
    if (in_buf[2] != PROTO_VERSION) {
        return PROTO_ERR_BAD_VER;
    }

    uint16_t payload_len = (uint16_t)(((uint16_t)in_buf[5] << 8) | (uint16_t)in_buf[6]);
    if (payload_len > PROTO_MAX_PAYLOAD) {
        return PROTO_ERR_BAD_LEN;
    }
    if (in_len != (size_t)PROTO_OVERHEAD + payload_len) {
        return PROTO_ERR_BAD_LEN;
    }

    uint16_t calc_crc = crc16_ccitt_false(&in_buf[2], 5u + payload_len);
    uint16_t recv_crc = (uint16_t)(((uint16_t)in_buf[7u + payload_len] << 8) |
                                   (uint16_t)in_buf[8u + payload_len]);
    if (calc_crc != recv_crc) {
        return PROTO_ERR_BAD_CRC;
    }

    out_frame->version = in_buf[2];
    out_frame->type    = in_buf[3];
    out_frame->seq     = in_buf[4];
    out_frame->len     = payload_len;
    if (payload_len > 0u) {
        memcpy(out_frame->payload, &in_buf[7], payload_len);
    }

    return PROTO_OK;
}

void proto_parser_init(proto_parser_t *p)
{
    if (p == NULL) {
        return;
    }
    memset(p, 0, sizeof(*p));
    p->state = PROTO_STATE_WAIT_SOF1;
}

int proto_parser_feed_byte(proto_parser_t *p, uint8_t byte, proto_frame_t *out_frame)
{
    if (p == NULL || out_frame == NULL) {
        return PROTO_ERR_ARG;
    }

    switch (p->state) {
    case PROTO_STATE_WAIT_SOF1:
        if (byte == PROTO_SOF_0) {
            p->buf[0] = byte;
            p->pos = 1u;
            p->state = PROTO_STATE_WAIT_SOF2;
        } else {
            p->stats.garbage_bytes++;
        }
        return 0;

    case PROTO_STATE_WAIT_SOF2:
        if (byte == PROTO_SOF_1) {
            p->buf[1] = byte;
            p->pos = 2u;
            p->state = PROTO_STATE_READ_HEADER;
        } else if (byte == PROTO_SOF_0) {
            p->stats.garbage_bytes++;
            p->buf[0] = byte;
            p->pos = 1u;
        } else {
            p->stats.garbage_bytes += 2u;
            p->pos = 0u;
            p->state = PROTO_STATE_WAIT_SOF1;
        }
        return 0;

    case PROTO_STATE_READ_HEADER:
        p->buf[p->pos] = byte;
        p->pos++;
        if (p->pos == 7u) {
            uint8_t ver = p->buf[2];
            uint16_t len = (uint16_t)(((uint16_t)p->buf[5] << 8) | (uint16_t)p->buf[6]);

            if (ver != PROTO_VERSION) {
                p->stats.bad_ver_errors++;
                p->pos = 0u;
                p->state = PROTO_STATE_WAIT_SOF1;
                return 0;
            }
            if (len > PROTO_MAX_PAYLOAD) {
                p->stats.bad_len_errors++;
                p->pos = 0u;
                p->state = PROTO_STATE_WAIT_SOF1;
                return 0;
            }

            p->payload_len = len;
            if (len == 0u) {
                p->state = PROTO_STATE_READ_CRC;
            } else {
                p->state = PROTO_STATE_READ_PAYLOAD;
            }
        }
        return 0;

    case PROTO_STATE_READ_PAYLOAD:
        p->buf[p->pos] = byte;
        p->pos++;
        if (p->pos == (size_t)7u + p->payload_len) {
            p->state = PROTO_STATE_READ_CRC;
        }
        return 0;

    case PROTO_STATE_READ_CRC:
        p->buf[p->pos] = byte;
        p->pos++;
        if (p->pos == (size_t)PROTO_OVERHEAD + p->payload_len) {
            int ret = proto_decode_frame(p->buf, p->pos, out_frame);
            p->pos = 0u;
            p->state = PROTO_STATE_WAIT_SOF1;
            if (ret == PROTO_OK) {
                p->stats.valid_frames++;
                return 1;
            } else if (ret == PROTO_ERR_BAD_CRC) {
                p->stats.crc_errors++;
                return 0;
            } else {
                return 0;
            }
        }
        return 0;

    default:
        p->pos = 0u;
        p->state = PROTO_STATE_WAIT_SOF1;
        return 0;
    }
}
int proto_parser_finish(proto_parser_t *p)
{
    if (p == NULL) {
        return PROTO_ERR_ARG;
    }
    if (p->state != PROTO_STATE_WAIT_SOF1) {
        p->stats.truncated_frames++;
        p->pos = 0u;
        p->payload_len = 0u;
        p->state = PROTO_STATE_WAIT_SOF1;
        return 1;
    }
    return PROTO_OK;
}

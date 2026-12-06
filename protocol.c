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

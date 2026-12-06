#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "protocol.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%d, expected=%d)\n",             \
                    (msg), (int)(actual), (int)(expected));                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

int main(void)
{
    /* 1. 电源遥测载荷编解码（正温度 + 负温度） */
    power_telemetry_t t_pos = {12000, 1500, 365};
    power_telemetry_t t_neg = {5000, 200, -55};
    power_telemetry_t decoded = {0, 0, 0};
    uint8_t payload[16];
    uint16_t payload_len = 0;

    static const uint8_t expected_payload[6] = {0x2E, 0xE0, 0x05, 0xDC, 0x01, 0x6D};
    EXPECT_EQ(proto_encode_telemetry(&t_pos, payload, sizeof(payload), &payload_len),
              PROTO_OK, "encode positive telemetry");
    EXPECT_EQ(payload_len, 6u, "telemetry payload length");
    EXPECT_EQ(memcmp(payload, expected_payload, sizeof(expected_payload)),
              0, "telemetry payload bytes");

    EXPECT_EQ(proto_decode_telemetry(payload, payload_len, &decoded),
              PROTO_OK, "decode positive telemetry");
    EXPECT_EQ(decoded.voltage_mv, 12000u, "positive voltage");
    EXPECT_EQ(decoded.current_ma, 1500u, "positive current");
    EXPECT_EQ(decoded.temp_deci_c, 365, "positive temp");

    EXPECT_EQ(proto_encode_telemetry(&t_neg, payload, sizeof(payload), &payload_len),
              PROTO_OK, "encode negative telemetry");
    EXPECT_EQ(proto_decode_telemetry(payload, payload_len, &decoded),
              PROTO_OK, "decode negative telemetry");
    EXPECT_EQ(decoded.voltage_mv, 5000u, "negative voltage");
    EXPECT_EQ(decoded.current_ma, 200u, "negative current");
    EXPECT_EQ(decoded.temp_deci_c, -55, "negative temp");

    /* 2. 整帧编码并与协议文档标准样例比对 */
    static const uint8_t expected_frame[15] = {
        0xAA, 0x55, 0x01, 0x01, 0x05, 0x00, 0x06,
        0x2E, 0xE0, 0x05, 0xDC, 0x01, 0x6D, 0x19, 0xC7
    };
    proto_frame_t tx_frame = {
        .version = PROTO_VERSION,
        .type    = PROTO_TYPE_TELEMETRY,
        .seq     = 5
    };
    EXPECT_EQ(proto_encode_telemetry(&t_pos, tx_frame.payload,
                                     sizeof(tx_frame.payload), &tx_frame.len),
              PROTO_OK, "encode telemetry into frame");

    uint8_t tx_buf[PROTO_MAX_FRAME_LEN];
    size_t tx_len = 0;
    EXPECT_EQ(proto_encode_frame(&tx_frame, tx_buf, sizeof(tx_buf), &tx_len),
              PROTO_OK, "encode full frame");
    EXPECT_EQ(tx_len, sizeof(expected_frame), "full frame length");
    EXPECT_EQ(memcmp(tx_buf, expected_frame, sizeof(expected_frame)),
              0, "full frame bytes match spec example");

    /* 3. 整帧解码 + 载荷还原 */
    proto_frame_t rx_frame;
    power_telemetry_t rx_tel = {0, 0, 0};
    EXPECT_EQ(proto_decode_frame(tx_buf, tx_len, &rx_frame),
              PROTO_OK, "decode valid frame");
    EXPECT_EQ(rx_frame.version, PROTO_VERSION, "decoded version");
    EXPECT_EQ(rx_frame.type, PROTO_TYPE_TELEMETRY, "decoded type");
    EXPECT_EQ(rx_frame.seq, 5u, "decoded seq");
    EXPECT_EQ(rx_frame.len, 6u, "decoded payload len");
    EXPECT_EQ(proto_decode_telemetry(rx_frame.payload, rx_frame.len, &rx_tel),
              PROTO_OK, "decode telemetry from frame");
    EXPECT_EQ(rx_tel.voltage_mv, 12000u, "end-to-end voltage");
    EXPECT_EQ(rx_tel.current_ma, 1500u, "end-to-end current");
    EXPECT_EQ(rx_tel.temp_deci_c, 365, "end-to-end temp");

    /* 4. 坏帧拦截：SOF / VER / 超长 LEN / 坏 CRC */
    uint8_t bad_buf[PROTO_MAX_FRAME_LEN];

    memcpy(bad_buf, tx_buf, tx_len);
    bad_buf[0] = 0x00;
    EXPECT_EQ(proto_decode_frame(bad_buf, tx_len, &rx_frame),
              PROTO_ERR_BAD_SOF, "reject bad SOF");

    memcpy(bad_buf, tx_buf, tx_len);
    bad_buf[2] = 0x99;
    EXPECT_EQ(proto_decode_frame(bad_buf, tx_len, &rx_frame),
              PROTO_ERR_BAD_VER, "reject bad version");

    memcpy(bad_buf, tx_buf, tx_len);
    bad_buf[5] = 0x01;
    bad_buf[6] = 0x01; /* 257 > PROTO_MAX_PAYLOAD */
    EXPECT_EQ(proto_decode_frame(bad_buf, tx_len, &rx_frame),
              PROTO_ERR_BAD_LEN, "reject payload len > 256");

    memcpy(bad_buf, tx_buf, tx_len);
    bad_buf[7] ^= 0x01;
    EXPECT_EQ(proto_decode_frame(bad_buf, tx_len, &rx_frame),
              PROTO_ERR_BAD_CRC, "reject bad CRC");

    /* 5. 截断帧（堆分配精确长度，配合 ASan 验证不越界）与尾随多余字节 */
    uint8_t *trunc = (uint8_t *)malloc(tx_len - 1u);
    if (trunc == NULL) {
        fprintf(stderr, "FAIL: malloc failed\n");
        return 1;
    }
    memcpy(trunc, tx_buf, tx_len - 1u);
    EXPECT_EQ(proto_decode_frame(trunc, tx_len - 1u, &rx_frame),
              PROTO_ERR_BAD_LEN, "reject truncated frame");
    free(trunc);

    memcpy(bad_buf, tx_buf, tx_len);
    bad_buf[tx_len] = 0xFF;
    EXPECT_EQ(proto_decode_frame(bad_buf, tx_len + 1u, &rx_frame),
              PROTO_ERR_BAD_LEN, "reject frame with trailing byte");

    /* 6. 0 字节载荷 QUERY 帧（最小合法帧 9 字节） */
    proto_frame_t q_tx = {
        .version = PROTO_VERSION,
        .type    = PROTO_TYPE_QUERY,
        .seq     = 0xFF,
        .len     = 0
    };
    uint8_t q_buf[32];
    size_t q_len = 0;
    proto_frame_t q_rx;
    EXPECT_EQ(proto_encode_frame(&q_tx, q_buf, sizeof(q_buf), &q_len),
              PROTO_OK, "encode zero-payload QUERY frame");
    EXPECT_EQ(q_len, PROTO_OVERHEAD, "QUERY frame length is 9");
    EXPECT_EQ(proto_decode_frame(q_buf, q_len, &q_rx),
              PROTO_OK, "decode zero-payload QUERY frame");
    EXPECT_EQ(q_rx.seq, 0xFFu, "QUERY decoded seq");
    EXPECT_EQ(q_rx.len, 0u, "QUERY decoded len");

    /* 7. 空指针与缓冲区不足边界检查 */
    EXPECT_EQ(proto_encode_frame(NULL, tx_buf, sizeof(tx_buf), &tx_len),
              PROTO_ERR_ARG, "encode NULL frame");
    EXPECT_EQ(proto_encode_frame(&tx_frame, tx_buf, 14u, &tx_len),
              PROTO_ERR_BUF_TOO_SMALL, "encode buffer too small");
    EXPECT_EQ(proto_decode_frame(tx_buf, 8u, &rx_frame),
              PROTO_ERR_BAD_LEN, "decode shorter than overhead");

    printf("ALL protocol tests PASSED!\n");
    return 0;
}

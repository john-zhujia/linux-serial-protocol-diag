#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define PROTO_SOF_0         0xAAu
#define PROTO_SOF_1         0x55u
#define PROTO_VERSION       0x01u
#define PROTO_MAX_PAYLOAD   256u
#define PROTO_OVERHEAD      9u   /* SOF(2)+VER(1)+TYPE(1)+SEQ(1)+LEN(2)+CRC16(2) */
#define PROTO_MAX_FRAME_LEN (PROTO_OVERHEAD + PROTO_MAX_PAYLOAD) /* 265 */

typedef enum {
    PROTO_TYPE_TELEMETRY = 0x01,
    PROTO_TYPE_QUERY     = 0x02,
    PROTO_TYPE_RESPONSE  = 0x03
} proto_type_t;

typedef enum {
    PROTO_OK                =  0,
    PROTO_ERR_ARG           = -1, /* 空指针等非法参数 */
    PROTO_ERR_BUF_TOO_SMALL = -2, /* 输出缓冲区容量不足 */
    PROTO_ERR_BAD_SOF       = -3, /* 帧头不是 AA 55 */
    PROTO_ERR_BAD_VER       = -4, /* 协议版本不是 0x01 */
    PROTO_ERR_BAD_LEN       = -5, /* LEN 超过 256，或输入长度与帧长不匹配 */
    PROTO_ERR_BAD_CRC       = -6  /* CRC16 校验失败 */
} proto_status_t;

typedef struct {
    uint8_t  version;
    uint8_t  type;
    uint8_t  seq;
    uint16_t len;
    uint8_t  payload[PROTO_MAX_PAYLOAD];
} proto_frame_t;

typedef struct {
    uint16_t voltage_mv;   /* 电压，单位 mV */
    uint16_t current_ma;   /* 电流，单位 mA */
    int16_t  temp_deci_c;  /* 温度，单位 0.1 ℃，可为负 */
} power_telemetry_t;

/* 通用帧编码：把结构体打包成大端字节流并追加 CRC16 */
int proto_encode_frame(const proto_frame_t *frame,
                       uint8_t *out_buf, size_t out_cap, size_t *out_len);

/* 通用单帧解码：检查帧头/版本/长度/CRC16，还原到结构体 */
int proto_decode_frame(const uint8_t *in_buf, size_t in_len,
                       proto_frame_t *out_frame);

/* 电源遥测载荷编码（逐字段大端，固定输出 6 字节） */
int proto_encode_telemetry(const power_telemetry_t *t,
                           uint8_t *payload, size_t payload_cap, uint16_t *out_len);

/* 电源遥测载荷解码（固定要求输入 6 字节） */
int proto_decode_telemetry(const uint8_t *payload, uint16_t payload_len,
                           power_telemetry_t *out_t);

#endif /* PROTOCOL_H */
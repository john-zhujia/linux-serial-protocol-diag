#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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
/* ===== D9 新增：增量字节流状态机解析器 ===== */

typedef enum {
    PROTO_STATE_WAIT_SOF1 = 0,  /* 等待第 1 字节帧头 0xAA */
    PROTO_STATE_WAIT_SOF2,      /* 等待第 2 字节帧头 0x55 */
    PROTO_STATE_READ_HEADER,    /* 收集 5 字节固定头：VER/TYPE/SEQ/LEN */
    PROTO_STATE_READ_PAYLOAD,   /* 收集 LEN 字节载荷 */
    PROTO_STATE_READ_CRC        /* 收集末尾 2 字节 CRC16 */
} proto_parser_state_t;

typedef struct {
    uint64_t valid_frames;      /* 成功解出的好帧总数 */
    uint64_t garbage_bytes;     /* 帧外丢弃的垃圾字节数 */
    uint64_t bad_ver_errors;    /* 版本号不对的坏帧数 */
    uint64_t bad_len_errors;    /* 长度超限 (>256) 的坏帧数 */
    uint64_t crc_errors;        /* CRC16 校验失败的坏帧数 */
    uint64_t truncated_frames;  /* 流/会话结束时停留在半截状态的残缺帧数 */
} proto_parser_stats_t;

typedef struct {
    proto_parser_state_t state;                    /* 当前状态 */
    uint8_t              buf[PROTO_MAX_FRAME_LEN]; /* 正在拼装的一帧（下标与协议文档一致） */
    size_t               pos;                      /* buf 里已经收了多少字节 */
    uint16_t             payload_len;              /* 本帧载荷长度（从固定头解出） */
    proto_parser_stats_t stats;                    /* 诊断统计计数 */
} proto_parser_t;

/* 初始化解析器：重置状态与所有统计计数 */
void proto_parser_init(proto_parser_t *p);

/* 逐字节喂入解析器：解出 1 个完整合法帧返回 1，未完成/坏帧返回 0，空指针返回 PROTO_ERR_ARG */
int proto_parser_feed_byte(proto_parser_t *p, uint8_t byte, proto_frame_t *out_frame);
int proto_parser_finish(proto_parser_t *p);

#ifdef __cplusplus
}
#endif
#endif /* PROTOCOL_H */

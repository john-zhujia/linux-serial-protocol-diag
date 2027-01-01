#ifndef PROTO_DIAG_H
#define PROTO_DIAG_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "protocol.h"
#include "proto_io.h"
#include "proto_txn.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *mode;         /* "telemetry" | "request_response" | "replay" */
    const char *source;       /* 串口设备路径或离线重放文件路径 */
    const char *exit_reason;  /* "normal" | "req_count_done" | "peer_hangup" | "sigint" | "io_error" | "timeout_error" */
    int64_t     duration_ms;
    int32_t     rsp_timeout_ms;
    uint64_t    rx_bytes;
    uint64_t    tx_bytes;
    uint64_t    rx_eagain;
    uint64_t    rx_eintr;
    uint64_t    poll_eintr;
    uint64_t    telemetry_frames;
    uint64_t    query_frames;
    uint64_t    response_frames;
    uint64_t    unknown_type_frames;
    uint64_t    telemetry_decode_errors;
    int         txn_enabled;
    proto_parser_stats_t parser;
    proto_tx_stats_t     tx;
    proto_txn_stats_t    txn;
} proto_diag_report_t;

/* 向指定流输出分类诊断摘要（用于终端展示与日志核对） */
void proto_diag_print_summary(FILE *fp, const proto_diag_report_t *report);

/* 将结构化 JSON 诊断报告写入 path；成功返回 0，失败返回 -1 */
int proto_diag_write_json(const char *path, const proto_diag_report_t *report);

/* 离线确定性重放原始二进制输入文件：
 * 按 chunk_size（传 0 时默认 4096 字节）分块喂入 proto_parser_feed_byte()，
 * 文件结束时调用 proto_parser_finish() 结算残缺截断帧，并将全部统计写入 report。
 * 成功返回 0，参数错误或 I/O 失败返回 -1。
 */
int proto_diag_replay_file(const char *path,
                           size_t chunk_size,
                           int verbose,
                           proto_diag_report_t *report);

#ifdef __cplusplus
}
#endif

#endif /* PROTO_DIAG_H */

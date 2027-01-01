#ifndef PROTO_TXN_H
#define PROTO_TXN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PROTO_TXN_IDLE = 0,        /* 无在途请求，可以发新请求 */
    PROTO_TXN_WAITING_RSP = 1  /* 已有 1 个在途请求，等待对应 seq 的 RESPONSE */
} proto_txn_state_t;

typedef enum {
    PROTO_RSP_MATCHED    = 0,  /* 正常匹配当前在途请求（并完成本次事务） */
    PROTO_RSP_LATE       = 1,  /* 属于已超时旧请求的迟到应答 */
    PROTO_RSP_DUPLICATE  = 2,  /* 属于已完成（或已收过迟到）请求的重复应答 */
    PROTO_RSP_UNEXPECTED = 3,  /* 从未发过或与当前状态不符的无关应答 */
    PROTO_RSP_ERR        = -1  /* 参数错误（如 txn == NULL） */
} proto_rsp_result_t;

typedef struct {
    uint64_t requests_sent;        /* 成功发起的请求总数 */
    uint64_t responses_matched;    /* 正常匹配完成的应答数 */
    uint64_t timeouts;             /* 超时次数 */
    uint64_t late_responses;       /* 迟到应答数 */
    uint64_t duplicate_responses;  /* 重复应答数 */
    uint64_t unexpected_responses; /* 无关/未知序号应答数 */
    int64_t  last_rtt_ms;          /* 最近一次正常应答的 RTT（ms），初始 -1 */
    int64_t  max_rtt_ms;           /* 最大 RTT（ms），初始 -1 */
} proto_txn_stats_t;

typedef struct {
    proto_txn_state_t state;
    uint8_t           pending_seq;
    int64_t           sent_at_ms;
    int64_t           deadline_ms;
    int32_t           timeout_ms;   /* 默认超时时间（必须 > 0） */
    uint8_t           seq_state[256];
    proto_txn_stats_t stats;
} proto_txn_t;

/* 初始化事务管理器：timeout_ms <= 0 返回 -1，成功返回 0 */
int proto_txn_init(proto_txn_t *txn, int32_t timeout_ms);

/* 是否允许发新请求：仅在 IDLE 状态返回 1，否则返回 0 */
int proto_txn_can_send(const proto_txn_t *txn);

/* 登记一个新发出的在途请求（仅 IDLE 允许）：成功返回 0，否则返回 -1 */
int proto_txn_start_request(proto_txn_t *txn, uint8_t seq, int64_t now_ms);

/* 驱动超时检查：若在途且 now_ms >= deadline_ms，则结转为超时并返回 1（timed_out_seq 可选输出）；否则返回 0；参数错返回 -1 */
int proto_txn_check_timeout(proto_txn_t *txn, int64_t now_ms, uint8_t *timed_out_seq);

/* 处理收到的 RESPONSE 帧：返回 proto_rsp_result_t；若 MATCHED 且 out_rtt_ms 非空则写入 RTT */
int proto_txn_on_response(proto_txn_t *txn, uint8_t seq, int64_t now_ms, int64_t *out_rtt_ms);

/* 返回距离当前截止时间还剩多少毫秒供 poll() 使用：
 * - IDLE（无在途请求）返回 -1
 * - 已到或已超过截止时间返回 0
 * - 未超时返回剩余毫秒数（上限可截断到 INT32_MAX）
 */
int proto_txn_next_timeout_ms(const proto_txn_t *txn, int64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* PROTO_TXN_H */

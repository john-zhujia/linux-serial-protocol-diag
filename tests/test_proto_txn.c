#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "proto_txn.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* 1. 初始化参数校验与默认态 */
static int test_init_and_args(void)
{
    proto_txn_t txn;
    uint8_t seq = 0;

    EXPECT_EQ(proto_txn_init(NULL, 500), -1, "init NULL rejected");
    EXPECT_EQ(proto_txn_init(&txn, 0), -1, "init timeout=0 rejected");
    EXPECT_EQ(proto_txn_init(&txn, -10), -1, "init timeout<0 rejected");
    EXPECT_EQ(proto_txn_init(&txn, 300), 0, "init timeout=300 succeeds");

    EXPECT_EQ(txn.state, PROTO_TXN_IDLE, "initial state IDLE");
    EXPECT_EQ(proto_txn_can_send(&txn), 1, "can_send true in IDLE");
    EXPECT_EQ(proto_txn_can_send(NULL), 0, "can_send NULL is 0");
    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 1000), -1, "next_timeout -1 in IDLE");
    EXPECT_EQ(proto_txn_next_timeout_ms(NULL, 1000), -1, "next_timeout NULL is -1");
    EXPECT_EQ(txn.stats.last_rtt_ms, -1, "last_rtt_ms initialized to -1");
    EXPECT_EQ(txn.stats.max_rtt_ms, -1, "max_rtt_ms initialized to -1");
    EXPECT_EQ(proto_txn_check_timeout(NULL, 0, &seq), -1, "check_timeout NULL rejected");
    EXPECT_EQ(proto_txn_check_timeout(&txn, 1000, &seq), 0, "check_timeout in IDLE returns 0");
    EXPECT_EQ(proto_txn_on_response(NULL, 0, 0, NULL), PROTO_RSP_ERR, "on_response NULL rejected");
    return 0;
}

/* 2. 正常请求-应答闭环与 RTT 统计（含 0ms RTT 边界） */
static int test_normal_match_and_rtt(void)
{
    proto_txn_t txn;
    int64_t rtt = -1;

    EXPECT_EQ(proto_txn_init(&txn, 500), 0, "init");

    /* 第 1 个请求：0 ms 极速返回 */
    EXPECT_EQ(proto_txn_start_request(&txn, 0, 1000), 0, "start seq=0");
    EXPECT_EQ(proto_txn_can_send(&txn), 0, "cannot send while WAITING_RSP");
    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 1000), 500, "remain 500 ms");
    EXPECT_EQ(proto_txn_on_response(&txn, 0, 1000, &rtt), PROTO_RSP_MATCHED, "match seq=0");
    EXPECT_EQ(rtt, 0, "rtt=0 ms");
    EXPECT_EQ(txn.stats.last_rtt_ms, 0, "last_rtt=0");
    EXPECT_EQ(txn.stats.max_rtt_ms, 0, "max_rtt=0");
    EXPECT_EQ(proto_txn_can_send(&txn), 1, "back to IDLE");

    /* 第 2 个请求：45 ms 返回 */
    EXPECT_EQ(proto_txn_start_request(&txn, 1, 2000), 0, "start seq=1");
    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 2045), 455, "remain 455 ms");
    EXPECT_EQ(proto_txn_on_response(&txn, 1, 2045, &rtt), PROTO_RSP_MATCHED, "match seq=1");
    EXPECT_EQ(rtt, 45, "rtt=45 ms");
    EXPECT_EQ(txn.stats.last_rtt_ms, 45, "last_rtt=45");
    EXPECT_EQ(txn.stats.max_rtt_ms, 45, "max_rtt=45");

    /* 第 3 个请求：12 ms 返回，max_rtt 保持 45 */
    EXPECT_EQ(proto_txn_start_request(&txn, 2, 3000), 0, "start seq=2");
    EXPECT_EQ(proto_txn_on_response(&txn, 2, 3012, &rtt), PROTO_RSP_MATCHED, "match seq=2");
    EXPECT_EQ(rtt, 12, "rtt=12 ms");
    EXPECT_EQ(txn.stats.last_rtt_ms, 12, "last_rtt=12");
    EXPECT_EQ(txn.stats.max_rtt_ms, 45, "max_rtt stays 45");
    EXPECT_EQ(txn.stats.requests_sent, 3, "requests_sent=3");
    EXPECT_EQ(txn.stats.responses_matched, 3, "responses_matched=3");
    return 0;
}

/* 3. 单在途约束：WAITING_RSP 状态下禁止发新请求 */
static int test_single_inflight_guard(void)
{
    proto_txn_t txn;
    EXPECT_EQ(proto_txn_init(&txn, 200), 0, "init");
    EXPECT_EQ(proto_txn_start_request(&txn, 7, 100), 0, "start seq=7");
    EXPECT_EQ(proto_txn_start_request(&txn, 8, 120), -1, "reject 2nd inflight request");
    EXPECT_EQ(txn.pending_seq, 7, "pending_seq unchanged");
    EXPECT_EQ(txn.stats.requests_sent, 1, "requests_sent still 1");
    EXPECT_EQ(txn.deadline_ms, 300, "deadline unchanged");
    return 0;
}

/* 4. 截止时间精确边界：deadline - 1 未超时，deadline 准时超时 */
static int test_timeout_exact_boundary(void)
{
    proto_txn_t txn;
    uint8_t to_seq = 0xFF;

    EXPECT_EQ(proto_txn_init(&txn, 250), 0, "init");
    EXPECT_EQ(proto_txn_start_request(&txn, 10, 1000), 0, "start seq=10");

    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 1249), 1, "1 ms before deadline");
    EXPECT_EQ(proto_txn_check_timeout(&txn, 1249, &to_seq), 0, "not timed out at deadline-1");
    EXPECT_EQ(txn.state, PROTO_TXN_WAITING_RSP, "still WAITING_RSP");

    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 1250), 0, "0 ms at exact deadline");
    EXPECT_EQ(proto_txn_check_timeout(&txn, 1250, &to_seq), 1, "timed out at exact deadline");
    EXPECT_EQ(to_seq, 10, "timed_out_seq=10");
    EXPECT_EQ(txn.state, PROTO_TXN_IDLE, "back to IDLE after timeout");
    EXPECT_EQ(txn.stats.timeouts, 1, "timeouts=1");

    /* 再次调用不会重复计数 */
    EXPECT_EQ(proto_txn_check_timeout(&txn, 1300, &to_seq), 0, "idempotent after timeout");
    EXPECT_EQ(txn.stats.timeouts, 1, "timeouts still 1");
    return 0;
}

/* 5. 核心验收：旧请求的迟到应答绝不能完成当前在途新请求 */
static int test_late_response_does_not_complete_new_request(void)
{
    proto_txn_t txn;
    uint8_t to_seq = 0;
    int64_t rtt = -1;

    EXPECT_EQ(proto_txn_init(&txn, 200), 0, "init");

    /* 发 seq=1，超时 */
    EXPECT_EQ(proto_txn_start_request(&txn, 1, 0), 0, "start seq=1");
    EXPECT_EQ(proto_txn_check_timeout(&txn, 200, &to_seq), 1, "seq=1 times out");
    EXPECT_EQ(to_seq, 1, "timed_out_seq=1");

    /* 发新请求 seq=2 */
    EXPECT_EQ(proto_txn_start_request(&txn, 2, 250), 0, "start seq=2");

    /* 此时 seq=1 的迟到应答到达：必须判 LATE，且保持等待 seq=2！ */
    EXPECT_EQ(proto_txn_on_response(&txn, 1, 280, &rtt), PROTO_RSP_LATE, "seq=1 classified LATE");
    EXPECT_EQ(txn.state, PROTO_TXN_WAITING_RSP, "still waiting for seq=2");
    EXPECT_EQ(txn.pending_seq, 2, "pending_seq still 2");
    EXPECT_EQ(txn.stats.late_responses, 1, "late_responses=1");
    EXPECT_EQ(txn.stats.responses_matched, 0, "not matched");
    EXPECT_EQ(rtt, -1, "out_rtt_ms untouched on LATE");

    /* 若 seq=1 再次重复到达：应判 DUPLICATE，仍不影响 seq=2 */
    EXPECT_EQ(proto_txn_on_response(&txn, 1, 290, &rtt), PROTO_RSP_DUPLICATE, "2nd seq=1 is DUP");
    EXPECT_EQ(txn.state, PROTO_TXN_WAITING_RSP, "still waiting for seq=2");
    EXPECT_EQ(txn.stats.duplicate_responses, 1, "duplicate_responses=1");

    /* seq=2 真正回复到达：正常匹配 */
    EXPECT_EQ(proto_txn_on_response(&txn, 2, 310, &rtt), PROTO_RSP_MATCHED, "seq=2 matches");
    EXPECT_EQ(rtt, 60, "seq=2 rtt=60 ms");
    EXPECT_EQ(txn.state, PROTO_TXN_IDLE, "back to IDLE");
    EXPECT_EQ(txn.stats.responses_matched, 1, "responses_matched=1");
    return 0;
}

/* 6. 未先调 check_timeout 时，刚好卡在/超过 deadline 收到同序号回复 -> 先超时后判 LATE */
static int test_response_at_or_after_deadline_becomes_late(void)
{
    proto_txn_t txn;
    int64_t rtt = -1;

    EXPECT_EQ(proto_txn_init(&txn, 100), 0, "init");
    EXPECT_EQ(proto_txn_start_request(&txn, 5, 500), 0, "start seq=5");

    /* 直接在 deadline (600 ms) 调用 on_response */
    EXPECT_EQ(proto_txn_on_response(&txn, 5, 600, &rtt), PROTO_RSP_LATE, "at deadline -> LATE");
    EXPECT_EQ(txn.state, PROTO_TXN_IDLE, "settled to IDLE");
    EXPECT_EQ(txn.stats.timeouts, 1, "timeouts=1");
    EXPECT_EQ(txn.stats.late_responses, 1, "late_responses=1");
    EXPECT_EQ(txn.stats.responses_matched, 0, "responses_matched=0");
    return 0;
}

/* 7. 重复应答（已完成请求重发）与无关/未知序号应答 */
static int test_duplicate_and_unexpected_responses(void)
{
    proto_txn_t txn;
    EXPECT_EQ(proto_txn_init(&txn, 300), 0, "init");

    /* IDLE 下收到从未发过的 seq=99 */
    EXPECT_EQ(proto_txn_on_response(&txn, 99, 10, NULL), PROTO_RSP_UNEXPECTED, "unexpected in IDLE");
    EXPECT_EQ(txn.stats.unexpected_responses, 1, "unexpected=1");

    /* 正常完成 seq=3 */
    EXPECT_EQ(proto_txn_start_request(&txn, 3, 100), 0, "start seq=3");
    EXPECT_EQ(proto_txn_on_response(&txn, 3, 120, NULL), PROTO_RSP_MATCHED, "match seq=3");

    /* IDLE 下再次收到 seq=3 -> DUPLICATE */
    EXPECT_EQ(proto_txn_on_response(&txn, 3, 125, NULL), PROTO_RSP_DUPLICATE, "dup seq=3 in IDLE");

    /* 发送 seq=4 在途期间，同时收到重复 seq=3 和未知 seq=77 -> 均不能影响 seq=4 */
    EXPECT_EQ(proto_txn_start_request(&txn, 4, 200), 0, "start seq=4");
    EXPECT_EQ(proto_txn_on_response(&txn, 3, 210, NULL), PROTO_RSP_DUPLICATE, "dup seq=3 while inflight");
    EXPECT_EQ(proto_txn_on_response(&txn, 77, 215, NULL), PROTO_RSP_UNEXPECTED, "unexpected seq=77 while inflight");
    EXPECT_EQ(txn.state, PROTO_TXN_WAITING_RSP, "seq=4 still inflight");
    EXPECT_EQ(txn.pending_seq, 4, "pending_seq still 4");

    EXPECT_EQ(proto_txn_on_response(&txn, 4, 230, NULL), PROTO_RSP_MATCHED, "match seq=4");
    EXPECT_EQ(txn.stats.responses_matched, 2, "matched=2");
    EXPECT_EQ(txn.stats.duplicate_responses, 2, "dup=2");
    EXPECT_EQ(txn.stats.unexpected_responses, 2, "unexpected=2");
    return 0;
}

/* 8. 序号 0..255 回绕复用与 next_timeout_ms 溢出截断 */
static int test_seq_wraparound_and_timeout_clamp(void)
{
    proto_txn_t txn;
    EXPECT_EQ(proto_txn_init(&txn, 100), 0, "init");

    int64_t t = 0;
    for (int i = 0; i < 300; i++) {
        uint8_t seq = (uint8_t)(i & 0xFF);
        EXPECT_EQ(proto_txn_start_request(&txn, seq, t), 0, "start wrap req");
        EXPECT_EQ(proto_txn_on_response(&txn, seq, t + 5, NULL), PROTO_RSP_MATCHED, "match wrap rsp");
        t += 10;
    }
    EXPECT_EQ(txn.stats.requests_sent, 300, "300 requests sent");
    EXPECT_EQ(txn.stats.responses_matched, 300, "300 responses matched");

    /* 测试 next_timeout_ms 超长剩余时间截断到 INT32_MAX */
    EXPECT_EQ(proto_txn_start_request(&txn, 0, (int64_t)INT32_MAX + 5000), 0, "start huge now_ms");
    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, 0), INT32_MAX, "clamped to INT32_MAX");
    EXPECT_EQ(proto_txn_next_timeout_ms(&txn, (int64_t)INT32_MAX + 6000), 0, "past deadline clamped to 0");
    return 0;
}

int main(void)
{
    if (test_init_and_args() != 0) return 1;
    if (test_normal_match_and_rtt() != 0) return 1;
    if (test_single_inflight_guard() != 0) return 1;
    if (test_timeout_exact_boundary() != 0) return 1;
    if (test_late_response_does_not_complete_new_request() != 0) return 1;
    if (test_response_at_or_after_deadline_becomes_late() != 0) return 1;
    if (test_duplicate_and_unexpected_responses() != 0) return 1;
    if (test_seq_wraparound_and_timeout_clamp() != 0) return 1;

    printf("ALL proto_txn tests PASSED! (8/8 suites)\n");
    return 0;
}

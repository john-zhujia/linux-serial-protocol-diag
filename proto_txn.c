#include "proto_txn.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

typedef enum {
    PROTO_SEQ_UNUSED    = 0,
    PROTO_SEQ_INFLIGHT  = 1,
    PROTO_SEQ_COMPLETED = 2,
    PROTO_SEQ_TIMED_OUT = 3
} proto_seq_state_t;

int proto_txn_init(proto_txn_t *txn, int32_t timeout_ms)
{
    if (txn == NULL || timeout_ms <= 0) {
        return -1;
    }

    memset(txn, 0, sizeof(*txn));
    txn->state = PROTO_TXN_IDLE;
    txn->timeout_ms = timeout_ms;
    txn->stats.last_rtt_ms = -1;
    txn->stats.max_rtt_ms = -1;
    return 0;
}

int proto_txn_can_send(const proto_txn_t *txn)
{
    if (txn == NULL) {
        return 0;
    }
    return (txn->state == PROTO_TXN_IDLE) ? 1 : 0;
}

int proto_txn_start_request(proto_txn_t *txn, uint8_t seq, int64_t now_ms)
{
    if (txn == NULL || txn->state != PROTO_TXN_IDLE || txn->timeout_ms <= 0) {
        return -1;
    }

    txn->state = PROTO_TXN_WAITING_RSP;
    txn->pending_seq = seq;
    txn->sent_at_ms = now_ms;
    txn->deadline_ms = now_ms + (int64_t)txn->timeout_ms;
    txn->seq_state[seq] = (uint8_t)PROTO_SEQ_INFLIGHT;
    txn->stats.requests_sent++;
    return 0;
}

int proto_txn_check_timeout(proto_txn_t *txn, int64_t now_ms, uint8_t *timed_out_seq)
{
    if (txn == NULL) {
        return -1;
    }
    if (txn->state != PROTO_TXN_WAITING_RSP) {
        return 0;
    }
    if (now_ms < txn->deadline_ms) {
        return 0;
    }

    if (timed_out_seq != NULL) {
        *timed_out_seq = txn->pending_seq;
    }
    txn->seq_state[txn->pending_seq] = (uint8_t)PROTO_SEQ_TIMED_OUT;
    txn->state = PROTO_TXN_IDLE;
    txn->stats.timeouts++;
    return 1;
}

int proto_txn_on_response(proto_txn_t *txn, uint8_t seq, int64_t now_ms, int64_t *out_rtt_ms)
{
    if (txn == NULL) {
        return PROTO_RSP_ERR;
    }

    /* 先结转已过截止线的在途请求，确保超时后到达的应答不会误判为正常匹配 */
    (void)proto_txn_check_timeout(txn, now_ms, NULL);

    if (txn->state == PROTO_TXN_WAITING_RSP && seq == txn->pending_seq) {
        int64_t rtt = now_ms - txn->sent_at_ms;
        if (rtt < 0) {
            rtt = 0;
        }
        txn->state = PROTO_TXN_IDLE;
        txn->seq_state[seq] = (uint8_t)PROTO_SEQ_COMPLETED;
        txn->stats.responses_matched++;
        txn->stats.last_rtt_ms = rtt;
        if (rtt > txn->stats.max_rtt_ms) {
            txn->stats.max_rtt_ms = rtt;
        }
        if (out_rtt_ms != NULL) {
            *out_rtt_ms = rtt;
        }
        return PROTO_RSP_MATCHED;
    }

    /* 以下分支严禁改动 txn->state / pending_seq，保证旧回复绝不会完成当前在途新请求 */
    switch ((proto_seq_state_t)txn->seq_state[seq]) {
    case PROTO_SEQ_TIMED_OUT:
        txn->seq_state[seq] = (uint8_t)PROTO_SEQ_COMPLETED;
        txn->stats.late_responses++;
        return PROTO_RSP_LATE;

    case PROTO_SEQ_COMPLETED:
        txn->stats.duplicate_responses++;
        return PROTO_RSP_DUPLICATE;

    case PROTO_SEQ_UNUSED:
    case PROTO_SEQ_INFLIGHT:
    default:
        txn->stats.unexpected_responses++;
        return PROTO_RSP_UNEXPECTED;
    }
}

int proto_txn_next_timeout_ms(const proto_txn_t *txn, int64_t now_ms)
{
    if (txn == NULL || txn->state != PROTO_TXN_WAITING_RSP) {
        return -1;
    }

    int64_t remain = txn->deadline_ms - now_ms;
    if (remain <= 0) {
        return 0;
    }
    if (remain > INT32_MAX) {
        return INT32_MAX;
    }
    return (int)remain;
}

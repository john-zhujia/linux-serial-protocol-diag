#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "proto_io.h"
#include "protocol.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* 构造一帧合法电源遥测帧（固定 15 字节） */
static int build_telemetry_frame(uint8_t seq, uint8_t *out, size_t cap, size_t *out_len)
{
    power_telemetry_t t = {
        .voltage_mv  = (uint16_t)(12000u + (seq % 10u) * 50u),
        .current_ma  = (uint16_t)(1500u + (seq % 5u) * 100u),
        .temp_deci_c = (int16_t)(365 - (int)(seq % 6u) * 100)
    };
    proto_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.version = PROTO_VERSION;
    frame.type    = PROTO_TYPE_TELEMETRY;
    frame.seq     = seq;

    if (proto_encode_telemetry(&t, frame.payload, sizeof(frame.payload), &frame.len) != PROTO_OK) {
        return -1;
    }
    if (proto_encode_frame(&frame, out, cap, out_len) != PROTO_OK) {
        return -1;
    }
    return 0;
}

/* 可脚本化的假写端：用于精确复现短写、EAGAIN、EWOULDBLOCK、EINTR 与错误 */
typedef struct {
    int     actions[16];     /* >0: 最多写这么多个字节; 0: 返回 0; <0: 返回 -1 并设 errno = -action */
    size_t  action_count;
    size_t  action_idx;
    int     force_over_write; /* 非 0 时故意返回 len + 5，测试越界返回防御 */
    uint8_t sink[4096];
    size_t  sink_len;
} mock_writer_t;

static mock_writer_t g_mock;

static void mock_reset(void)
{
    memset(&g_mock, 0, sizeof(g_mock));
}

static ssize_t mock_write_fn(int fd, const void *buf, size_t len)
{
    (void)fd;
    if (g_mock.force_over_write) {
        return (ssize_t)(len + 5u);
    }
    if (g_mock.action_idx >= g_mock.action_count) {
        /* 剧本播完后默认一次写完 */
        if (g_mock.sink_len + len > sizeof(g_mock.sink)) {
            errno = ENOSPC;
            return -1;
        }
        memcpy(g_mock.sink + g_mock.sink_len, buf, len);
        g_mock.sink_len += len;
        return (ssize_t)len;
    }

    int act = g_mock.actions[g_mock.action_idx++];
    if (act < 0) {
        errno = -act;
        return -1;
    }
    if (act == 0) {
        return 0;
    }

    size_t to_write = ((size_t)act < len) ? (size_t)act : len;
    if (g_mock.sink_len + to_write > sizeof(g_mock.sink)) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(g_mock.sink + g_mock.sink_len, buf, to_write);
    g_mock.sink_len += to_write;
    return (ssize_t)to_write;
}

/* 1. 参数防御与空闲态 */
static int test_args_and_idle(void)
{
    proto_tx_buf_t tx;
    uint8_t sample[4] = {1, 2, 3, 4};
    size_t written = 99u;

    proto_tx_init(NULL);
    EXPECT_EQ(proto_tx_has_pending(NULL), 0, "has_pending(NULL)");
    EXPECT_EQ(proto_tx_load(NULL, sample, sizeof(sample)), -1, "load(NULL tx)");
    EXPECT_EQ(proto_tx_flush(NULL, -1, mock_write_fn, &written), PROTO_TX_ERR, "flush(NULL tx)");
    EXPECT_EQ(written, 0u, "written_now reset on NULL tx");

    proto_tx_init(&tx);
    EXPECT_EQ(proto_tx_has_pending(&tx), 0, "fresh tx idle");
    EXPECT_EQ(proto_tx_load(&tx, NULL, 4u), -1, "load(NULL data)");
    EXPECT_EQ(proto_tx_load(&tx, sample, 0u), -1, "load(len=0)");
    EXPECT_EQ(proto_tx_load(&tx, sample, PROTO_MAX_FRAME_LEN + 1u), -1, "load(len>max)");

    written = 77u;
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_IDLE, "flush empty");
    EXPECT_EQ(written, 0u, "written_now=0 on idle");
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, NULL), PROTO_TX_IDLE, "flush empty NULL written_now");

    printf("[PASS] suite 1: args & idle\n");
    return 0;
}

/* 2. 单次写完完整帧 */
static int test_full_write(void)
{
    proto_tx_buf_t tx;
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    size_t written = 0;

    EXPECT_EQ(build_telemetry_frame(7u, raw, sizeof(raw), &raw_len), 0, "build frame");
    EXPECT_EQ(raw_len, 15u, "telemetry frame len");

    proto_tx_init(&tx);
    mock_reset();

    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load frame");
    EXPECT_EQ(proto_tx_has_pending(&tx), 1, "pending after load");
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_COMPLETE, "full write complete");
    EXPECT_EQ(written, 15u, "written_now=15");
    EXPECT_EQ(proto_tx_has_pending(&tx), 0, "idle after complete");
    EXPECT_EQ(tx.stats.frames_sent, 1u, "frames_sent=1");
    EXPECT_EQ(tx.stats.bytes_sent, 15u, "bytes_sent=15");
    EXPECT_EQ(tx.stats.short_writes, 0u, "short_writes=0");
    EXPECT_EQ(g_mock.sink_len, 15u, "sink len=15");
    EXPECT_EQ(memcmp(g_mock.sink, raw, raw_len), 0, "sink bytes match");

    printf("[PASS] suite 2: full write\n");
    return 0;
}

/* 3. 分段短写续发 + 未发完禁止覆盖 */
static int test_short_write_resume(void)
{
    proto_tx_buf_t tx;
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    size_t written = 0;

    EXPECT_EQ(build_telemetry_frame(12u, raw, sizeof(raw), &raw_len), 0, "build frame");

    proto_tx_init(&tx);
    mock_reset();
    /* 15 字节拆成 4 + 4 + 4 + 3 */
    g_mock.actions[0] = 4;
    g_mock.actions[1] = 4;
    g_mock.actions[2] = 4;
    g_mock.actions[3] = 4;
    g_mock.action_count = 4;

    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load frame");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "step 1 short write");
    EXPECT_EQ(written, 4u, "step 1 wrote 4");
    EXPECT_EQ(tx.offset, 4u, "offset=4");
    /* 关键保护：未发完时绝不能覆盖缓冲区 */
    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), -1, "reject load while pending");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "step 2 short write");
    EXPECT_EQ(written, 4u, "step 2 wrote 4");
    EXPECT_EQ(tx.offset, 8u, "offset=8");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "step 3 short write");
    EXPECT_EQ(written, 4u, "step 3 wrote 4");
    EXPECT_EQ(tx.offset, 12u, "offset=12");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_COMPLETE, "step 4 complete");
    EXPECT_EQ(written, 3u, "step 4 wrote 3");
    EXPECT_EQ(proto_tx_has_pending(&tx), 0, "idle after final chunk");
    EXPECT_EQ(tx.stats.frames_sent, 1u, "frames_sent=1");
    EXPECT_EQ(tx.stats.bytes_sent, 15u, "bytes_sent=15");
    EXPECT_EQ(tx.stats.short_writes, 3u, "short_writes=3");
    EXPECT_EQ(g_mock.sink_len, 15u, "sink len=15");
    EXPECT_EQ(memcmp(g_mock.sink, raw, raw_len), 0, "reassembled bytes exact match");

    /* 用 D9 状态机解码验证完整合法 */
    proto_parser_t parser;
    proto_frame_t decoded;
    proto_parser_init(&parser);
    int got = 0;
    for (size_t i = 0; i < g_mock.sink_len; i++) {
        int r = proto_parser_feed_byte(&parser, g_mock.sink[i], &decoded);
        if (r == 1) {
            got++;
        }
    }
    EXPECT_EQ(got, 1, "parser decoded 1 frame");
    EXPECT_EQ(decoded.seq, 12u, "decoded seq=12");
    EXPECT_EQ(parser.stats.crc_errors, 0u, "zero crc errors");

    printf("[PASS] suite 3: short write resume & overwrite guard\n");
    return 0;
}

/* 4. 短写中途遇到 EAGAIN / EWOULDBLOCK 后继续续发 */
static int test_eagain_mid_frame(void)
{
    proto_tx_buf_t tx;
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    size_t written = 0;

    EXPECT_EQ(build_telemetry_frame(21u, raw, sizeof(raw), &raw_len), 0, "build frame");

    proto_tx_init(&tx);
    mock_reset();
    g_mock.actions[0] = 5;            /* 先写 5 B */
    g_mock.actions[1] = -EAGAIN;      /* 内核缓冲满 */
    g_mock.actions[2] = -EWOULDBLOCK; /* 仍然满 */
    g_mock.actions[3] = 0;            /* 0 字节不死循环 */
    g_mock.actions[4] = 10;           /* 写完剩下 10 B */
    g_mock.action_count = 5;

    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load frame");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "wrote 5 B");
    EXPECT_EQ(written, 5u, "written=5");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "EAGAIN pending");
    EXPECT_EQ(written, 0u, "written=0 on EAGAIN");
    EXPECT_EQ(tx.offset, 5u, "offset preserved on EAGAIN");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "EWOULDBLOCK pending");
    EXPECT_EQ(written, 0u, "written=0 on EWOULDBLOCK");
    EXPECT_EQ(tx.offset, 5u, "offset preserved on EWOULDBLOCK");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_PENDING, "n==0 pending");
    EXPECT_EQ(tx.offset, 5u, "offset preserved on n==0");

    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_COMPLETE, "resume remaining 10 B");
    EXPECT_EQ(written, 10u, "written=10");
    EXPECT_EQ(tx.stats.short_writes, 1u, "short_writes=1");
    EXPECT_EQ(tx.stats.tx_eagain, 2u, "tx_eagain=2");
    EXPECT_EQ(tx.stats.frames_sent, 1u, "frames_sent=1");
    EXPECT_EQ(memcmp(g_mock.sink, raw, raw_len), 0, "bytes exact match after EAGAIN");

    printf("[PASS] suite 4: EAGAIN / EWOULDBLOCK mid-frame resume\n");
    return 0;
}

/* 5. EINTR 信号中断自动重试 */
static int test_eintr_retry(void)
{
    proto_tx_buf_t tx;
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    size_t written = 0;

    EXPECT_EQ(build_telemetry_frame(33u, raw, sizeof(raw), &raw_len), 0, "build frame");

    proto_tx_init(&tx);
    mock_reset();
    g_mock.actions[0] = -EINTR;
    g_mock.actions[1] = -EINTR;
    g_mock.actions[2] = 15;
    g_mock.action_count = 3;

    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load frame");
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, &written), PROTO_TX_COMPLETE, "EINTR auto-retry");
    EXPECT_EQ(written, 15u, "written=15 after EINTR retries");
    EXPECT_EQ(tx.stats.tx_eintr, 2u, "tx_eintr=2");
    EXPECT_EQ(tx.stats.frames_sent, 1u, "frames_sent=1");
    EXPECT_EQ(memcmp(g_mock.sink, raw, raw_len), 0, "bytes exact match after EINTR");

    printf("[PASS] suite 5: EINTR automatic retry\n");
    return 0;
}

/* 6. 真实写错误保留 errno + 异常返回值防御 */
static int test_real_errors(void)
{
    proto_tx_buf_t tx;
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;

    EXPECT_EQ(build_telemetry_frame(44u, raw, sizeof(raw), &raw_len), 0, "build frame");

    proto_tx_init(&tx);
    mock_reset();
    g_mock.actions[0] = -EIO;
    g_mock.action_count = 1;

    EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load frame");
    errno = 0;
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, NULL), PROTO_TX_ERR, "EIO returns ERR");
    EXPECT_EQ(errno, EIO, "errno preserved as EIO");
    EXPECT_EQ(tx.stats.tx_errors, 1u, "tx_errors=1");

    /* 异常返回值 > remaining 防御 */
    mock_reset();
    g_mock.force_over_write = 1;
    EXPECT_EQ(proto_tx_flush(&tx, -1, mock_write_fn, NULL), PROTO_TX_ERR, "over-write returns ERR");
    EXPECT_EQ(tx.stats.tx_errors, 2u, "tx_errors=2");

    printf("[PASS] suite 6: real write errors & bounds defense\n");
    return 0;
}

/* 7. 真实 Linux 内核非阻塞 pipe() 背压测试（write_fn == NULL，走真正 write()） */
static int test_real_kernel_pipe_backpressure(void)
{
    int pfd[2] = {-1, -1};
    EXPECT_EQ(pipe(pfd), 0, "create pipe");

    int rflags = fcntl(pfd[0], F_GETFL, 0);
    int wflags = fcntl(pfd[1], F_GETFL, 0);
    EXPECT_EQ(rflags >= 0, 1, "get read flags");
    EXPECT_EQ(wflags >= 0, 1, "get write flags");
    EXPECT_EQ(fcntl(pfd[0], F_SETFL, rflags | O_NONBLOCK), 0, "set read O_NONBLOCK");
    EXPECT_EQ(fcntl(pfd[1], F_SETFL, wflags | O_NONBLOCK), 0, "set write O_NONBLOCK");

    proto_tx_buf_t tx;
    proto_parser_t parser;
    proto_tx_init(&tx);
    proto_parser_init(&parser);

    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    uint8_t tx_seq = 0;
    uint64_t expected_frames = 0;

    /* 持续向非阻塞管道写入直到真正塞满内核缓冲触发短写或 EAGAIN */
    int hit_backpressure = 0;
    for (int i = 0; i < 10000; i++) {
        EXPECT_EQ(build_telemetry_frame(tx_seq, raw, sizeof(raw), &raw_len), 0, "build pipe frame");
        EXPECT_EQ(proto_tx_load(&tx, raw, raw_len), 0, "load pipe frame");
        int st = proto_tx_flush(&tx, pfd[1], NULL, NULL);
        if (st == PROTO_TX_COMPLETE) {
            tx_seq++;
            expected_frames++;
        } else if (st == PROTO_TX_PENDING) {
            /* 若是短写触发 PENDING，再冲一次确认真正碰到 EAGAIN */
            if (tx.stats.tx_eagain == 0u) {
                st = proto_tx_flush(&tx, pfd[1], NULL, NULL);
                EXPECT_EQ(st, PROTO_TX_PENDING, "follow-up flush hits EAGAIN");
            }
            hit_backpressure = 1;
            break;
        } else {
            fprintf(stderr, "FAIL: unexpected pipe flush err=%d errno=%d\n", st, errno);
            close(pfd[0]);
            close(pfd[1]);
            return 1;
        }
    }

    EXPECT_EQ(hit_backpressure, 1, "real kernel pipe triggered backpressure");
    EXPECT_EQ(proto_tx_has_pending(&tx), 1, "unfinished frame kept in tx buffer");
    EXPECT_EQ(tx.stats.tx_eagain > 0u, 1, "real kernel EAGAIN observed");

    /* 边从读端排空管道，边把悬而未决的那帧续发完毕 */
    uint8_t rx_buf[1024];
    proto_frame_t frame;
    uint8_t expect_rx_seq = 0;
    int pending_finished = 0;

    for (int round = 0; round < 200; round++) {
        for (;;) {
            ssize_t r = read(pfd[0], rx_buf, sizeof(rx_buf));
            if (r > 0) {
                for (ssize_t k = 0; k < r; k++) {
                    int pr = proto_parser_feed_byte(&parser, rx_buf[k], &frame);
                    if (pr == 1) {
                        EXPECT_EQ(frame.seq, expect_rx_seq, "pipe seq continuity");
                        expect_rx_seq++;
                    }
                }
            } else {
                break;
            }
        }

        if (!pending_finished) {
            int st = proto_tx_flush(&tx, pfd[1], NULL, NULL);
            if (st == PROTO_TX_COMPLETE) {
                pending_finished = 1;
                expected_frames++;
            } else {
                EXPECT_EQ(st, PROTO_TX_PENDING, "resume pipe pending");
            }
        } else if (parser.stats.valid_frames == expected_frames) {
            break;
        }
    }

    close(pfd[0]);
    close(pfd[1]);

    EXPECT_EQ(pending_finished, 1, "pending frame finished after drain");
    EXPECT_EQ(proto_parser_finish(&parser), 0, "no truncated frame on pipe");
    EXPECT_EQ(tx.stats.frames_sent, expected_frames, "tx frames_sent matches");
    EXPECT_EQ(parser.stats.valid_frames, expected_frames, "rx valid_frames matches tx");
    EXPECT_EQ(parser.stats.garbage_bytes, 0u, "zero garbage bytes");
    EXPECT_EQ(parser.stats.crc_errors, 0u, "zero crc errors");
    EXPECT_EQ(parser.stats.truncated_frames, 0u, "zero truncated frames");

    printf("[PASS] suite 7: real Linux kernel O_NONBLOCK pipe backpressure "
           "(frames=%llu, short_writes=%llu, eagain=%llu)\n",
           (unsigned long long)tx.stats.frames_sent,
           (unsigned long long)tx.stats.short_writes,
           (unsigned long long)tx.stats.tx_eagain);
    return 0;
}

int main(void)
{
    if (test_args_and_idle() != 0) return 1;
    if (test_full_write() != 0) return 1;
    if (test_short_write_resume() != 0) return 1;
    if (test_eagain_mid_frame() != 0) return 1;
    if (test_eintr_retry() != 0) return 1;
    if (test_real_errors() != 0) return 1;
    if (test_real_kernel_pipe_backpressure() != 0) return 1;

    printf("ALL 7/7 proto_io test suites PASSED!\n");
    return 0;
}

#ifndef PROTO_IO_H
#define PROTO_IO_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 可注入写回调：传 NULL 时默认调用系统 write()；单测时可注入假函数精确模拟短写/EAGAIN/EINTR */
typedef ssize_t (*proto_write_fn)(int fd, const void *buf, size_t len);

typedef enum {
    PROTO_TX_IDLE     =  0, /* 缓冲区本来就空，无需发送 */
    PROTO_TX_COMPLETE =  1, /* 本次把整帧剩余字节全部发完（内部已清零 len/offset） */
    PROTO_TX_PENDING  =  2, /* 发生短写或 EAGAIN，仍有未发字节，调用方需保持 POLLOUT */
    PROTO_TX_ERR      = -1  /* 参数错误或非 EAGAIN/EINTR 的真实写错误（errno 保持原值） */
} proto_tx_status_t;

typedef struct {
    uint64_t frames_sent;   /* 完整发完的帧数 */
    uint64_t bytes_sent;    /* 成功写入的总字节数 */
    uint64_t short_writes;  /* 短写次数（0 < n < remaining） */
    uint64_t tx_eagain;     /* 遇到 EAGAIN / EWOULDBLOCK 次数 */
    uint64_t tx_eintr;      /* 遇到 EINTR 重试次数 */
    uint64_t tx_errors;     /* 其他真实写错误次数 */
} proto_tx_stats_t;

typedef struct {
    uint8_t          buf[PROTO_MAX_FRAME_LEN];
    size_t           len;     /* 待发帧总长度（0 表示空闲） */
    size_t           offset;  /* 已成功写入的偏移（0 <= offset <= len） */
    proto_tx_stats_t stats;
} proto_tx_buf_t;

/* 初始化缓冲区与统计计数 */
void proto_tx_init(proto_tx_buf_t *tx);

/* 判断是否还有未发完的待发字节：有返回 1，无（或 tx==NULL）返回 0 */
int proto_tx_has_pending(const proto_tx_buf_t *tx);

/* 装载一帧待发数据：仅在无未发数据时允许装载；成功返回 0，否则返回 -1 */
int proto_tx_load(proto_tx_buf_t *tx, const uint8_t *data, size_t len);

/* 尝试从 tx->buf + tx->offset 写入剩余字节；written_now 可为 NULL，非空时返回本次实际写入字节数 */
int proto_tx_flush(proto_tx_buf_t *tx, int fd, proto_write_fn write_fn, size_t *written_now);

#ifdef __cplusplus
}
#endif

#endif /* PROTO_IO_H */
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "protocol.h"
#include <unistd.h>
#include <errno.h>
#include "proto_io.h"
#include <string.h>
void proto_tx_init(proto_tx_buf_t *tx)
{
    if (tx == NULL) {
        return;
    }
    tx->len = 0u;
    tx->offset = 0u;
    memset(tx, 0, sizeof(*tx));
}
int proto_tx_has_pending(const proto_tx_buf_t *tx)
{
    if (tx == NULL) {
        return 0;
    }
    return (tx->len > tx->offset) ? 1 : 0;
}
int proto_tx_load(proto_tx_buf_t *tx, const uint8_t *data, size_t len)
{
    if(tx == NULL || data == NULL || len == 0 || len > sizeof(tx->buf)) {
        return -1;
    }
    if (proto_tx_has_pending(tx)) {
        return -1;
    }
    memcpy(tx->buf, data, len);
    tx->len = len;
    tx->offset = 0u;    
    return 0;
}
int proto_tx_flush(proto_tx_buf_t *tx, int fd, proto_write_fn write_fn, size_t *written_now)
{
    if(written_now != NULL) {
        *written_now = 0u;
    }
    if(tx==NULL) {
        return PROTO_TX_ERR;
    }
    if(tx->offset >= tx->len) {
        tx->len = 0u; tx->offset = 0u;
        return PROTO_TX_IDLE;
    }
    proto_write_fn fn = (write_fn != NULL) ? write_fn : write;
    while(1)
    {
        ssize_t n = fn(fd, tx->buf + tx->offset, tx->len - tx->offset);
        if(n > 0) {
            if((size_t)n>(tx->len - tx->offset)) {
                /* write() 返回值大于剩余字节数，属于异常情况 */
                tx->stats.tx_errors++;
                return PROTO_TX_ERR;
            }
            tx->offset += (size_t)n;
            tx->stats.bytes_sent += (uint64_t)n;
            if(written_now != NULL) {
                *written_now += (size_t)n;
            }
            if(tx->offset == tx->len) {
                tx->stats.frames_sent++;
                tx->len = 0u;
                tx->offset = 0u;
                return PROTO_TX_COMPLETE;
            } else {
                tx->stats.short_writes++;
                return PROTO_TX_PENDING;
            }
        } else if(n == 0) {
         
            return PROTO_TX_PENDING;
        } else {
            /* n < 0，发生错误 */
            if(errno == EAGAIN || errno == EWOULDBLOCK) {
                tx->stats.tx_eagain++;
                return PROTO_TX_PENDING;
            } else if(errno == EINTR) {
                tx->stats.tx_eintr++;
                continue; /* 重试 */
            } else {
                tx->stats.tx_errors++;
                return PROTO_TX_ERR;
            }
        }
    }
    
}

#include <stdio.h>
#include <string.h>

#include "protocol.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int build_telemetry_frame(uint8_t seq, uint16_t v_mv, uint16_t i_ma,
                                 int16_t temp_deci, uint8_t *out_buf,
                                 size_t out_cap, size_t *out_len)
{
    power_telemetry_t t = {v_mv, i_ma, temp_deci};
    proto_frame_t f;
    memset(&f, 0, sizeof(f));
    f.version = PROTO_VERSION;
    f.type = PROTO_TYPE_TELEMETRY;
    f.seq = seq;

    if (proto_encode_telemetry(&t, f.payload, sizeof(f.payload), &f.len) != PROTO_OK) {
        return -1;
    }
    if (proto_encode_frame(&f, out_buf, out_cap, out_len) != PROTO_OK) {
        return -1;
    }
    return 0;
}

static int feed_in_chunks(proto_parser_t *p, const uint8_t *stream,
                          size_t stream_len, size_t chunk_size,
                          proto_frame_t *frames, size_t max_frames,
                          size_t *out_count)
{
    size_t count = 0u;
    size_t offset = 0u;

    while (offset < stream_len) {
        size_t take = stream_len - offset;
        if (take > chunk_size) {
            take = chunk_size;
        }
        for (size_t i = 0u; i < take; i++) {
            proto_frame_t tmp;
            int ret = proto_parser_feed_byte(p, stream[offset + i], &tmp);
            if (ret < 0) {
                return ret;
            }
            if (ret == 1) {
                if (count < max_frames) {
                    frames[count] = tmp;
                }
                count++;
            }
        }
        offset += take;
    }

    *out_count = count;
    return 0;
}

static int test_fragmentation_consistency(void)
{
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0u;
    EXPECT_EQ(build_telemetry_frame(5u, 12000u, 1500u, 365, raw, sizeof(raw), &raw_len),
              0, "build standard frame");
    EXPECT_EQ(raw_len, 15u, "standard frame length");

    static const size_t chunk_sizes[] = {1u, 3u, 7u, 15u};
    for (size_t c = 0u; c < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]); c++) {
        proto_parser_t p;
        proto_frame_t out[2];
        size_t count = 0u;
        power_telemetry_t tel;

        proto_parser_init(&p);
        EXPECT_EQ(feed_in_chunks(&p, raw, raw_len, chunk_sizes[c], out, 2u, &count),
                  0, "feed chunked frame");
        EXPECT_EQ(count, 1u, "chunked decoded count");
        EXPECT_EQ(p.stats.valid_frames, 1u, "chunked valid_frames");
        EXPECT_EQ(p.stats.garbage_bytes, 0u, "chunked garbage_bytes");
        EXPECT_EQ(p.stats.bad_ver_errors, 0u, "chunked bad_ver_errors");
        EXPECT_EQ(p.stats.bad_len_errors, 0u, "chunked bad_len_errors");
        EXPECT_EQ(p.stats.crc_errors, 0u, "chunked crc_errors");

        EXPECT_EQ(out[0].version, PROTO_VERSION, "chunked version");
        EXPECT_EQ(out[0].type, PROTO_TYPE_TELEMETRY, "chunked type");
        EXPECT_EQ(out[0].seq, 5u, "chunked seq");
        EXPECT_EQ(out[0].len, 6u, "chunked len");
        EXPECT_EQ(proto_decode_telemetry(out[0].payload, out[0].len, &tel),
                  PROTO_OK, "chunked telemetry decode");
        EXPECT_EQ(tel.voltage_mv, 12000u, "chunked voltage");
        EXPECT_EQ(tel.current_ma, 1500u, "chunked current");
        EXPECT_EQ(tel.temp_deci_c, 365, "chunked temp");
    }
    return 0;
}

static int test_concatenated_frames(void)
{
    uint8_t f1[PROTO_MAX_FRAME_LEN], f2[PROTO_MAX_FRAME_LEN], f3[PROTO_MAX_FRAME_LEN];
    size_t l1 = 0u, l2 = 0u, l3 = 0u;

    EXPECT_EQ(build_telemetry_frame(10u, 12000u, 1500u, 365, f1, sizeof(f1), &l1),
              0, "build concat frame 1");

    proto_frame_t q = {.version = PROTO_VERSION, .type = PROTO_TYPE_QUERY, .seq = 11u, .len = 0u};
    EXPECT_EQ(proto_encode_frame(&q, f2, sizeof(f2), &l2), PROTO_OK, "build concat query frame");
    EXPECT_EQ(l2, 9u, "query frame length");

    EXPECT_EQ(build_telemetry_frame(12u, 5000u, 200u, -55, f3, sizeof(f3), &l3),
              0, "build concat frame 3");

    uint8_t stream[128];
    memcpy(stream, f1, l1);
    memcpy(stream + l1, f2, l2);
    memcpy(stream + l1 + l2, f3, l3);
    size_t total = l1 + l2 + l3;

    /* Test both full-buffer delivery and 4-byte cross-boundary chunks. */
    static const size_t chunk_sizes[] = {64u, 4u};
    for (size_t c = 0u; c < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]); c++) {
        proto_parser_t p;
        proto_frame_t out[4];
        size_t count = 0u;
        power_telemetry_t tel;

        proto_parser_init(&p);
        EXPECT_EQ(feed_in_chunks(&p, stream, total, chunk_sizes[c], out, 4u, &count),
                  0, "feed concatenated stream");
        EXPECT_EQ(count, 3u, "concat decoded count");
        EXPECT_EQ(p.stats.valid_frames, 3u, "concat valid_frames");
        EXPECT_EQ(p.stats.garbage_bytes, 0u, "concat garbage_bytes");
        EXPECT_EQ(p.stats.crc_errors, 0u, "concat crc_errors");

        EXPECT_EQ(out[0].seq, 10u, "concat frame 0 seq");
        EXPECT_EQ(out[0].len, 6u, "concat frame 0 len");
        EXPECT_EQ(out[1].seq, 11u, "concat frame 1 seq");
        EXPECT_EQ(out[1].type, PROTO_TYPE_QUERY, "concat frame 1 type");
        EXPECT_EQ(out[1].len, 0u, "concat frame 1 empty payload");
        EXPECT_EQ(out[2].seq, 12u, "concat frame 2 seq");
        EXPECT_EQ(proto_decode_telemetry(out[2].payload, out[2].len, &tel),
                  PROTO_OK, "concat frame 2 telemetry");
        EXPECT_EQ(tel.temp_deci_c, -55, "concat frame 2 negative temp");
    }
    return 0;
}

static int test_garbage_prefix_and_repeated_sof(void)
{
    static const uint8_t garbage[] = {0xFF, 0x00, 0x12, 0xAA, 0x33, 0xAA, 0xAA};
    uint8_t good[PROTO_MAX_FRAME_LEN];
    size_t good_len = 0u;
    EXPECT_EQ(build_telemetry_frame(15u, 3300u, 100u, 250, good, sizeof(good), &good_len),
              0, "build frame after garbage");

    uint8_t stream[64];
    memcpy(stream, garbage, sizeof(garbage));
    memcpy(stream + sizeof(garbage), good, good_len);

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(&p);
    EXPECT_EQ(feed_in_chunks(&p, stream, sizeof(garbage) + good_len, 5u, out, 2u, &count),
              0, "feed garbage + frame");

    EXPECT_EQ(count, 1u, "garbage recovery decoded count");
    EXPECT_EQ(p.stats.valid_frames, 1u, "garbage recovery valid_frames");
    EXPECT_EQ(p.stats.garbage_bytes, sizeof(garbage), "exact garbage byte count");
    EXPECT_EQ(p.stats.crc_errors, 0u, "garbage recovery crc_errors");
    EXPECT_EQ(out[0].seq, 15u, "garbage recovery seq");
    return 0;
}

static int test_bad_ver_recovery(void)
{
    uint8_t bad[PROTO_MAX_FRAME_LEN], good[PROTO_MAX_FRAME_LEN];
    size_t bad_len = 0u, good_len = 0u;
    EXPECT_EQ(build_telemetry_frame(1u, 12000u, 1500u, 365, bad, sizeof(bad), &bad_len),
              0, "build base frame for bad_ver");
    bad[2] = 0x99u; /* corrupt version */

    EXPECT_EQ(build_telemetry_frame(20u, 12100u, 1400u, 350, good, sizeof(good), &good_len),
              0, "build good frame after bad_ver");

    uint8_t stream[64];
    memcpy(stream, bad, bad_len);
    memcpy(stream + bad_len, good, good_len);

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(&p);
    EXPECT_EQ(feed_in_chunks(&p, stream, bad_len + good_len, 3u, out, 2u, &count),
              0, "feed bad_ver + good");

    EXPECT_EQ(count, 1u, "bad_ver recovery count");
    EXPECT_EQ(p.stats.bad_ver_errors, 1u, "bad_ver_errors count");
    EXPECT_EQ(p.stats.valid_frames, 1u, "bad_ver valid_frames");
    EXPECT_EQ(out[0].seq, 20u, "bad_ver recovered seq");
    return 0;
}

static int test_bad_len_recovery(void)
{
    static const uint8_t bad_hdr[] = {
        PROTO_SOF_0, PROTO_SOF_1, PROTO_VERSION, PROTO_TYPE_TELEMETRY, 0x02, 0x01, 0x01
    }; /* LEN = 257 > 256 */
    uint8_t good[PROTO_MAX_FRAME_LEN];
    size_t good_len = 0u;
    EXPECT_EQ(build_telemetry_frame(21u, 11900u, 1600u, 370, good, sizeof(good), &good_len),
              0, "build good frame after bad_len");

    uint8_t stream[64];
    memcpy(stream, bad_hdr, sizeof(bad_hdr));
    memcpy(stream + sizeof(bad_hdr), good, good_len);

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(&p);
    EXPECT_EQ(feed_in_chunks(&p, stream, sizeof(bad_hdr) + good_len, 2u, out, 2u, &count),
              0, "feed bad_len + good");

    EXPECT_EQ(count, 1u, "bad_len recovery count");
    EXPECT_EQ(p.stats.bad_len_errors, 1u, "bad_len_errors count");
    EXPECT_EQ(p.stats.valid_frames, 1u, "bad_len valid_frames");
    EXPECT_EQ(p.stats.garbage_bytes, 0u, "bad_len no extra garbage");
    EXPECT_EQ(out[0].seq, 21u, "bad_len recovered seq");
    return 0;
}

static int test_bad_crc_recovery(void)
{
    uint8_t bad[PROTO_MAX_FRAME_LEN], good[PROTO_MAX_FRAME_LEN];
    size_t bad_len = 0u, good_len = 0u;
    EXPECT_EQ(build_telemetry_frame(3u, 12000u, 1500u, 365, bad, sizeof(bad), &bad_len),
              0, "build frame for bad_crc");
    bad[7] ^= 0x01u; /* flip 1 bit in payload */

    EXPECT_EQ(build_telemetry_frame(22u, 12500u, 1300u, 310, good, sizeof(good), &good_len),
              0, "build good frame after bad_crc");

    uint8_t stream[64];
    memcpy(stream, bad, bad_len);
    memcpy(stream + bad_len, good, good_len);

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(&p);
    EXPECT_EQ(feed_in_chunks(&p, stream, bad_len + good_len, 4u, out, 2u, &count),
              0, "feed bad_crc + good");

    EXPECT_EQ(count, 1u, "bad_crc recovery count");
    EXPECT_EQ(p.stats.crc_errors, 1u, "crc_errors count");
    EXPECT_EQ(p.stats.valid_frames, 1u, "bad_crc valid_frames");
    EXPECT_EQ(p.stats.garbage_bytes, 0u, "bad_crc garbage_bytes");
    EXPECT_EQ(out[0].seq, 22u, "bad_crc recovered seq");
    return 0;
}

static int test_max_payload_and_null_guards(void)
{
    proto_frame_t max_f;
    memset(&max_f, 0, sizeof(max_f));
    max_f.version = PROTO_VERSION;
    max_f.type = PROTO_TYPE_RESPONSE;
    max_f.seq = 255u;
    max_f.len = PROTO_MAX_PAYLOAD;
    for (size_t i = 0u; i < PROTO_MAX_PAYLOAD; i++) {
        max_f.payload[i] = (uint8_t)i;
    }

    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0u;
    EXPECT_EQ(proto_encode_frame(&max_f, raw, sizeof(raw), &raw_len),
              PROTO_OK, "encode 256B max payload frame");
    EXPECT_EQ(raw_len, PROTO_MAX_FRAME_LEN, "max frame length 265");

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(NULL);
    proto_parser_init(&p);

    EXPECT_EQ(proto_parser_feed_byte(NULL, 0xAA, &out[0]), PROTO_ERR_ARG, "null parser");
    EXPECT_EQ(proto_parser_feed_byte(&p, 0xAA, NULL), PROTO_ERR_ARG, "null out_frame");

    EXPECT_EQ(feed_in_chunks(&p, raw, raw_len, 17u, out, 2u, &count),
              0, "feed 265B max frame");
    EXPECT_EQ(count, 1u, "max frame decoded count");
    EXPECT_EQ(out[0].len, PROTO_MAX_PAYLOAD, "max frame payload len");
    EXPECT_EQ(memcmp(out[0].payload, max_f.payload, PROTO_MAX_PAYLOAD),
              0, "max frame payload content");
    return 0;
}

static int test_truncated_frame_finish(void)
{
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0u;
    EXPECT_EQ(build_telemetry_frame(30u, 12000u, 1500u, 365, raw, sizeof(raw), &raw_len),
              0, "build frame for truncation test");
    EXPECT_EQ(raw_len, 15u, "truncation test frame len");

    EXPECT_EQ(proto_parser_finish(NULL), PROTO_ERR_ARG, "finish null guard");

    proto_parser_t p;
    proto_frame_t out[2];
    size_t count = 0u;
    proto_parser_init(&p);

    /* 1. 正常完整帧结束后调用 finish：不应误报截断 */
    EXPECT_EQ(feed_in_chunks(&p, raw, raw_len, 4u, out, 2u, &count),
              0, "feed full frame before finish");
    EXPECT_EQ(count, 1u, "full frame decoded");
    EXPECT_EQ(proto_parser_finish(&p), 0, "finish on idle returns 0");
    EXPECT_EQ(p.stats.valid_frames, 1u, "valid_frames == 1");
    EXPECT_EQ(p.stats.truncated_frames, 0u, "no false truncation on complete frame");

    /* 2. 喂入半截帧（15B 中的前 9B）：未调 finish 前不应误报 */
    EXPECT_EQ(feed_in_chunks(&p, raw, 9u, 3u, out, 2u, &count),
              0, "feed partial frame");
    EXPECT_EQ(count, 0u, "partial frame not decoded");
    EXPECT_EQ(p.stats.truncated_frames, 0u, "partial read alone must not report truncated");

    /* 3. 会话结束调用 finish：应检出 1 次截断并复位 */
    EXPECT_EQ(proto_parser_finish(&p), 1, "finish detects truncated frame");
    EXPECT_EQ(p.stats.truncated_frames, 1u, "truncated_frames == 1");
    EXPECT_EQ(p.state, PROTO_STATE_WAIT_SOF1, "state reset to WAIT_SOF1");
    EXPECT_EQ(p.pos, 0u, "pos reset to 0");

    /* 4. 重复调用 finish：不重复计数 */
    EXPECT_EQ(proto_parser_finish(&p), 0, "second finish returns 0");
    EXPECT_EQ(p.stats.truncated_frames, 1u, "truncated_frames stays 1");

    /* 5. 复位后再来一帧好帧：应能正常解析 */
    EXPECT_EQ(feed_in_chunks(&p, raw, raw_len, 5u, out, 2u, &count),
              0, "feed good frame after truncation reset");
    EXPECT_EQ(count, 1u, "recovered frame count");
    EXPECT_EQ(out[0].seq, 30u, "recovered frame seq");
    EXPECT_EQ(p.stats.valid_frames, 2u, "valid_frames == 2");
    EXPECT_EQ(p.stats.truncated_frames, 1u, "truncated_frames still 1");
    return 0;
}

int main(void)
{
    if (test_fragmentation_consistency() != 0) return 1;
    if (test_concatenated_frames() != 0) return 1;
    if (test_garbage_prefix_and_repeated_sof() != 0) return 1;
    if (test_bad_ver_recovery() != 0) return 1;
    if (test_bad_len_recovery() != 0) return 1;
    if (test_bad_crc_recovery() != 0) return 1;
    if (test_max_payload_and_null_guards() != 0) return 1;
    if (test_truncated_frame_finish() != 0) return 1;

    printf("ALL parser tests PASSED! (8/8 suites)\n");
    return 0;
}

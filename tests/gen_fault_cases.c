#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "protocol.h"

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

static int write_bin_file(const char *path, const uint8_t *data, size_t len)
{
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        fprintf(stderr, "Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (len > 0u && fwrite(data, 1u, len, fp) != len) {
        fprintf(stderr, "Failed to write %s: %s\n", path, strerror(errno));
        fclose(fp);
        return -1;
    }
    if (fclose(fp) != 0) {
        fprintf(stderr, "Failed to close %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

static int verify_fixture(const char *name, const uint8_t *data, size_t len,
                          uint64_t exp_valid, uint64_t exp_garbage,
                          uint64_t exp_bad_ver, uint64_t exp_bad_len,
                          uint64_t exp_crc, uint64_t exp_trunc)
{
    proto_parser_t p;
    proto_frame_t frame;
    proto_parser_init(&p);

    for (size_t i = 0u; i < len; i++) {
        int ret = proto_parser_feed_byte(&p, data[i], &frame);
        if (ret < 0) {
            fprintf(stderr, "Parser error on %s at byte %zu: %d\n", name, i, ret);
            return -1;
        }
    }
    if (proto_parser_finish(&p) < 0) {
        fprintf(stderr, "Parser finish error on %s\n", name);
        return -1;
    }

    if (p.stats.valid_frames != exp_valid ||
        p.stats.garbage_bytes != exp_garbage ||
        p.stats.bad_ver_errors != exp_bad_ver ||
        p.stats.bad_len_errors != exp_bad_len ||
        p.stats.crc_errors != exp_crc ||
        p.stats.truncated_frames != exp_trunc) {
        fprintf(stderr,
                "Stats mismatch on %s: got valid=%llu garbage=%llu bad_ver=%llu "
                "bad_len=%llu crc=%llu trunc=%llu\n",
                name,
                (unsigned long long)p.stats.valid_frames,
                (unsigned long long)p.stats.garbage_bytes,
                (unsigned long long)p.stats.bad_ver_errors,
                (unsigned long long)p.stats.bad_len_errors,
                (unsigned long long)p.stats.crc_errors,
                (unsigned long long)p.stats.truncated_frames);
        return -1;
    }

    printf("Generated %-38s (%2zu bytes) -> valid=%llu garbage=%llu bad_ver=%llu "
           "bad_len=%llu crc=%llu trunc=%llu\n",
           name, len,
           (unsigned long long)exp_valid,
           (unsigned long long)exp_garbage,
           (unsigned long long)exp_bad_ver,
           (unsigned long long)exp_bad_len,
           (unsigned long long)exp_crc,
           (unsigned long long)exp_trunc);
    return 0;
}

int main(int argc, char *argv[])
{
    const char *out_dir = (argc > 1) ? argv[1] : "tests/fixtures";
    if (mkdir(out_dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "Failed to create dir %s: %s\n", out_dir, strerror(errno));
        return 1;
    }

    char path[256];
    uint8_t buf[256];
    uint8_t f1[PROTO_MAX_FRAME_LEN], f2[PROTO_MAX_FRAME_LEN], f3[PROTO_MAX_FRAME_LEN];
    size_t l1 = 0u, l2 = 0u, l3 = 0u, total = 0u;

    /* 01: Normal concatenated multi-frame (telemetry + empty query + negative temp) */
    if (build_telemetry_frame(0u, 12000u, 1500u, 365, f1, sizeof(f1), &l1) != 0) return 1;
    proto_frame_t q = {.version = PROTO_VERSION, .type = PROTO_TYPE_QUERY, .seq = 1u, .len = 0u};
    if (proto_encode_frame(&q, f2, sizeof(f2), &l2) != PROTO_OK) return 1;
    if (build_telemetry_frame(2u, 5000u, 200u, -55, f3, sizeof(f3), &l3) != 0) return 1;
    memcpy(buf, f1, l1);
    memcpy(buf + l1, f2, l2);
    memcpy(buf + l1 + l2, f3, l3);
    total = l1 + l2 + l3;
    snprintf(path, sizeof(path), "%s/01_normal_multi.bin", out_dir);
    if (write_bin_file(path, buf, total) != 0) return 1;
    if (verify_fixture(path, buf, total, 3, 0, 0, 0, 0, 0) != 0) return 1;

    /* 02: Normal 2 frames intended for slow fragmented injection (1~3B chunks) */
    if (build_telemetry_frame(10u, 12100u, 1600u, 285, f1, sizeof(f1), &l1) != 0) return 1;
    if (build_telemetry_frame(11u, 12200u, 1700u, 290, f2, sizeof(f2), &l2) != 0) return 1;
    memcpy(buf, f1, l1);
    memcpy(buf + l1, f2, l2);
    total = l1 + l2;
    snprintf(path, sizeof(path), "%s/02_fragmented.bin", out_dir);
    if (write_bin_file(path, buf, total) != 0) return 1;
    if (verify_fixture(path, buf, total, 2, 0, 0, 0, 0, 0) != 0) return 1;

    /* 03: Garbage prefix + repeated SOF + 1-bit flipped bad CRC + good recovery */
    static const uint8_t garbage[] = {0xFF, 0x00, 0x12, 0xAA, 0x33, 0xAA, 0xAA};
    if (build_telemetry_frame(19u, 12000u, 1500u, 365, f1, sizeof(f1), &l1) != 0) return 1;
    f1[7] ^= 0x01u; /* corrupt payload bit -> CRC mismatch */
    if (build_telemetry_frame(20u, 12500u, 1300u, 310, f2, sizeof(f2), &l2) != 0) return 1;
    memcpy(buf, garbage, sizeof(garbage));
    memcpy(buf + sizeof(garbage), f1, l1);
    memcpy(buf + sizeof(garbage) + l1, f2, l2);
    total = sizeof(garbage) + l1 + l2;
    snprintf(path, sizeof(path), "%s/03_garbage_badcrc_recover.bin", out_dir);
    if (write_bin_file(path, buf, total) != 0) return 1;
    if (verify_fixture(path, buf, total, 1, 7, 0, 0, 1, 0) != 0) return 1;

    /* 04: Bad version header + bad length (>256) header + good recovery */
    static const uint8_t bad_ver_hdr[] = {
        PROTO_SOF_0, PROTO_SOF_1, 0x99u, PROTO_TYPE_TELEMETRY, 0x01u, 0x00u, 0x06u
    };
    static const uint8_t bad_len_hdr[] = {
        PROTO_SOF_0, PROTO_SOF_1, PROTO_VERSION, PROTO_TYPE_TELEMETRY, 0x02u, 0x01u, 0x01u
    }; /* LEN = 257 */
    if (build_telemetry_frame(30u, 11900u, 1600u, 370, f1, sizeof(f1), &l1) != 0) return 1;
    memcpy(buf, bad_ver_hdr, sizeof(bad_ver_hdr));
    memcpy(buf + sizeof(bad_ver_hdr), bad_len_hdr, sizeof(bad_len_hdr));
    memcpy(buf + sizeof(bad_ver_hdr) + sizeof(bad_len_hdr), f1, l1);
    total = sizeof(bad_ver_hdr) + sizeof(bad_len_hdr) + l1;
    snprintf(path, sizeof(path), "%s/04_bad_ver_and_len.bin", out_dir);
    if (write_bin_file(path, buf, total) != 0) return 1;
    if (verify_fixture(path, buf, total, 1, 0, 1, 1, 0, 0) != 0) return 1;

    /* 05: 1 good frame + truncated tail (first 9 bytes of a 15-byte frame) */
    if (build_telemetry_frame(40u, 12000u, 1500u, 365, f1, sizeof(f1), &l1) != 0) return 1;
    if (build_telemetry_frame(41u, 11800u, 1400u, 300, f2, sizeof(f2), &l2) != 0) return 1;
    size_t partial_len = 9u;
    memcpy(buf, f1, l1);
    memcpy(buf + l1, f2, partial_len);
    total = l1 + partial_len;
    snprintf(path, sizeof(path), "%s/05_truncated_tail.bin", out_dir);
    if (write_bin_file(path, buf, total) != 0) return 1;
    if (verify_fixture(path, buf, total, 1, 0, 0, 0, 0, 1) != 0) return 1;

    return 0;
}

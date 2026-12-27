#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "proto_diag.h"

#define EXPECT_EQ(actual, expected, msg)                                       \
    do {                                                                       \
        if ((actual) != (expected)) {                                          \
            fprintf(stderr, "FAIL: %s (actual=%lld, expected=%lld)\n",         \
                    (msg), (long long)(actual), (long long)(expected));        \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int test_replay_all_fixtures_and_chunks(void)
{
    const size_t chunks[] = { 1u, 3u, 7u, 64u, 0u };
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
        proto_diag_report_t r;

        EXPECT_EQ(proto_diag_replay_file("tests/fixtures/01_normal_multi.bin", chunks[c], 0, &r), 0, "replay 01");
        EXPECT_EQ(r.rx_bytes, 39, "01 bytes");
        EXPECT_EQ(r.parser.valid_frames, 3, "01 valid");
        EXPECT_EQ(r.telemetry_frames, 2, "01 telemetry");
        EXPECT_EQ(r.query_frames, 1, "01 query");
        EXPECT_EQ(r.parser.crc_errors, 0, "01 crc_err");
        EXPECT_EQ(r.parser.truncated_frames, 0, "01 truncated");

        EXPECT_EQ(proto_diag_replay_file("tests/fixtures/02_fragmented.bin", chunks[c], 0, &r), 0, "replay 02");
        EXPECT_EQ(r.rx_bytes, 30, "02 bytes");
        EXPECT_EQ(r.parser.valid_frames, 2, "02 valid");
        EXPECT_EQ(r.parser.truncated_frames, 0, "02 truncated");

        EXPECT_EQ(proto_diag_replay_file("tests/fixtures/03_garbage_badcrc_recover.bin", chunks[c], 0, &r), 0, "replay 03");
        EXPECT_EQ(r.rx_bytes, 37, "03 bytes");
        EXPECT_EQ(r.parser.valid_frames, 1, "03 valid");
        EXPECT_EQ(r.parser.garbage_bytes, 7, "03 garbage");
        EXPECT_EQ(r.parser.crc_errors, 1, "03 crc_err");

        EXPECT_EQ(proto_diag_replay_file("tests/fixtures/04_bad_ver_and_len.bin", chunks[c], 0, &r), 0, "replay 04");
        EXPECT_EQ(r.rx_bytes, 29, "04 bytes");
        EXPECT_EQ(r.parser.valid_frames, 1, "04 valid");
        EXPECT_EQ(r.parser.bad_ver_errors, 1, "04 bad_ver");
        EXPECT_EQ(r.parser.bad_len_errors, 1, "04 bad_len");

        EXPECT_EQ(proto_diag_replay_file("tests/fixtures/05_truncated_tail.bin", chunks[c], 0, &r), 0, "replay 05");
        EXPECT_EQ(r.rx_bytes, 24, "05 bytes");
        EXPECT_EQ(r.parser.valid_frames, 1, "05 valid");
        EXPECT_EQ(r.parser.truncated_frames, 1, "05 truncated");
    }
    return 0;
}

static int test_json_write_and_error_handling(void)
{
    proto_diag_report_t r;
    memset(&r, 0, sizeof(r));
    r.mode = "request_response";
    r.source = "/dev/pts/\"9\"\\test";
    r.exit_reason = "req_count_done";
    r.duration_ms = 1234;
    r.rsp_timeout_ms = 250;
    r.txn_enabled = 1;
    r.rx_bytes = 120;
    r.tx_bytes = 54;
    r.parser.valid_frames = 7;
    r.parser.crc_errors = 1;
    r.txn.requests_sent = 6;
    r.txn.responses_matched = 4;
    r.txn.timeouts = 2;
    r.txn.late_responses = 1;
    r.txn.duplicate_responses = 1;
    r.txn.unexpected_responses = 1;
    r.txn.last_rtt_ms = 18;
    r.txn.max_rtt_ms = 42;

    EXPECT_EQ(proto_diag_replay_file(NULL, 16, 0, &r), -1, "replay NULL path");
    EXPECT_EQ(proto_diag_replay_file("tests/fixtures/does_not_exist.bin", 16, 0, &r), -1, "replay missing file");
    EXPECT_EQ(proto_diag_write_json(NULL, &r), -1, "write_json NULL path");
    EXPECT_EQ(proto_diag_write_json("/nonexistent_dir_xyz/report.json", &r), -1, "write_json bad dir");

    const char *tmp_path = "/tmp/test_proto_diag_report.json";
    EXPECT_EQ(proto_diag_write_json(tmp_path, &r), 0, "write_json succeeds");

    FILE *fp = fopen(tmp_path, "r");
    if (fp == NULL) {
        fprintf(stderr, "FAIL: cannot reopen %s\n", tmp_path);
        return 1;
    }
    char content[4096];
    size_t n = fread(content, 1u, sizeof(content) - 1u, fp);
    fclose(fp);
    unlink(tmp_path);
    content[n] = '\0';

    if (strstr(content, "\"mode\": \"request_response\"") == NULL ||
        strstr(content, "\"source\": \"/dev/pts/\\\"9\\\"\\\\test\"") == NULL ||
        strstr(content, "\"late_responses\": 1") == NULL ||
        strstr(content, "\"max_rtt_ms\": 42") == NULL) {
        fprintf(stderr, "FAIL: unexpected JSON content:\n%s\n", content);
        return 1;
    }
    return 0;
}

int main(void)
{
    if (test_replay_all_fixtures_and_chunks() != 0) return 1;
    if (test_json_write_and_error_handling() != 0) return 1;

    printf("ALL proto_diag tests PASSED! (2/2 suites)\n");
    return 0;
}

#include "proto_diag.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>

static void write_json_escaped(FILE *fp, const char *s)
{
    fputc('"', fp);
    if (s != NULL) {
        for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
            switch (*p) {
            case '"':  fputs("\\\"", fp); break;
            case '\\': fputs("\\\\", fp); break;
            case '\b': fputs("\\b", fp);  break;
            case '\f': fputs("\\f", fp);  break;
            case '\n': fputs("\\n", fp);  break;
            case '\r': fputs("\\r", fp);  break;
            case '\t': fputs("\\t", fp);  break;
            default:
                if (*p < 0x20u) {
                    fprintf(fp, "\\u%04x", (unsigned int)*p);
                } else {
                    fputc((int)*p, fp);
                }
                break;
            }
        }
    }
    fputc('"', fp);
}

void proto_diag_print_summary(FILE *fp, const proto_diag_report_t *r)
{
    if (fp == NULL || r == NULL) {
        return;
    }

    const char *mode = (r->mode != NULL) ? r->mode : "unknown";
    const char *src  = (r->source != NULL) ? r->source : "";
    const char *why  = (r->exit_reason != NULL) ? r->exit_reason : "normal";

    fprintf(fp, "=== Protocol Diagnostic Report ===\n");
    fprintf(fp, "mode=%s, source=%s, exit_reason=%s, duration_ms=%" PRId64 "\n",
            mode, src, why, r->duration_ms);
    fprintf(fp, "bytes: rx=%" PRIu64 ", tx=%" PRIu64 "\n",
            r->rx_bytes, r->tx_bytes);
    fprintf(fp, "parser: valid=%" PRIu64 ", garbage=%" PRIu64 ", bad_ver=%" PRIu64
                ", bad_len=%" PRIu64 ", crc_err=%" PRIu64 ", truncated=%" PRIu64 "\n",
            r->parser.valid_frames,
            r->parser.garbage_bytes,
            r->parser.bad_ver_errors,
            r->parser.bad_len_errors,
            r->parser.crc_errors,
            r->parser.truncated_frames);
    fprintf(fp, "frames: telemetry=%" PRIu64 ", query=%" PRIu64 ", response=%" PRIu64
                ", unknown_type=%" PRIu64 ", telemetry_decode_err=%" PRIu64 "\n",
            r->telemetry_frames,
            r->query_frames,
            r->response_frames,
            r->unknown_type_frames,
            r->telemetry_decode_errors);
    fprintf(fp, "io: tx_frames=%" PRIu64 ", short_writes=%" PRIu64 ", tx_eagain=%" PRIu64
                ", tx_eintr=%" PRIu64 ", tx_err=%" PRIu64 ", rx_eagain=%" PRIu64
                ", rx_eintr=%" PRIu64 ", poll_eintr=%" PRIu64 "\n",
            r->tx.frames_sent,
            r->tx.short_writes,
            r->tx.tx_eagain,
            r->tx.tx_eintr,
            r->tx.tx_errors,
            r->rx_eagain,
            r->rx_eintr,
            r->poll_eintr);
    if (r->txn_enabled) {
        fprintf(fp, "txn (timeout_ms=%" PRId32 "): req_sent=%" PRIu64 ", matched=%" PRIu64
                    ", timeouts=%" PRIu64 ", late=%" PRIu64 ", duplicate=%" PRIu64
                    ", unexpected=%" PRIu64 ", last_rtt_ms=%" PRId64 ", max_rtt_ms=%" PRId64 "\n",
                r->rsp_timeout_ms,
                r->txn.requests_sent,
                r->txn.responses_matched,
                r->txn.timeouts,
                r->txn.late_responses,
                r->txn.duplicate_responses,
                r->txn.unexpected_responses,
                r->txn.last_rtt_ms,
                r->txn.max_rtt_ms);
    }
    fprintf(fp, "==================================\n");
}

int proto_diag_write_json(const char *path, const proto_diag_report_t *r)
{
    if (path == NULL || path[0] == '\0' || r == NULL) {
        return -1;
    }

    FILE *fp = fopen(path, "w");
    if (fp == NULL) {
        return -1;
    }

    fputs("{\n", fp);
    fputs("  \"mode\": ", fp);
    write_json_escaped(fp, (r->mode != NULL) ? r->mode : "unknown");
    fputs(",\n", fp);

    fputs("  \"source\": ", fp);
    write_json_escaped(fp, (r->source != NULL) ? r->source : "");
    fputs(",\n", fp);

    fputs("  \"exit_reason\": ", fp);
    write_json_escaped(fp, (r->exit_reason != NULL) ? r->exit_reason : "normal");
    fputs(",\n", fp);

    fprintf(fp, "  \"duration_ms\": %" PRId64 ",\n", r->duration_ms);
    fprintf(fp, "  \"rsp_timeout_ms\": %" PRId32 ",\n", r->rsp_timeout_ms);
    fprintf(fp, "  \"txn_enabled\": %s,\n", r->txn_enabled ? "true" : "false");

    fprintf(fp, "  \"bytes\": {\n");
    fprintf(fp, "    \"rx\": %" PRIu64 ",\n", r->rx_bytes);
    fprintf(fp, "    \"tx\": %" PRIu64 "\n", r->tx_bytes);
    fprintf(fp, "  },\n");

    fprintf(fp, "  \"parser\": {\n");
    fprintf(fp, "    \"valid_frames\": %" PRIu64 ",\n", r->parser.valid_frames);
    fprintf(fp, "    \"garbage_bytes\": %" PRIu64 ",\n", r->parser.garbage_bytes);
    fprintf(fp, "    \"bad_ver_errors\": %" PRIu64 ",\n", r->parser.bad_ver_errors);
    fprintf(fp, "    \"bad_len_errors\": %" PRIu64 ",\n", r->parser.bad_len_errors);
    fprintf(fp, "    \"crc_errors\": %" PRIu64 ",\n", r->parser.crc_errors);
    fprintf(fp, "    \"truncated_frames\": %" PRIu64 "\n", r->parser.truncated_frames);
    fprintf(fp, "  },\n");

    fprintf(fp, "  \"frames\": {\n");
    fprintf(fp, "    \"telemetry\": %" PRIu64 ",\n", r->telemetry_frames);
    fprintf(fp, "    \"query\": %" PRIu64 ",\n", r->query_frames);
    fprintf(fp, "    \"response\": %" PRIu64 ",\n", r->response_frames);
    fprintf(fp, "    \"unknown_type\": %" PRIu64 ",\n", r->unknown_type_frames);
    fprintf(fp, "    \"telemetry_decode_errors\": %" PRIu64 "\n", r->telemetry_decode_errors);
    fprintf(fp, "  },\n");

    fprintf(fp, "  \"io\": {\n");
    fprintf(fp, "    \"tx_frames\": %" PRIu64 ",\n", r->tx.frames_sent);
    fprintf(fp, "    \"tx_bytes\": %" PRIu64 ",\n", r->tx.bytes_sent);
    fprintf(fp, "    \"short_writes\": %" PRIu64 ",\n", r->tx.short_writes);
    fprintf(fp, "    \"tx_eagain\": %" PRIu64 ",\n", r->tx.tx_eagain);
    fprintf(fp, "    \"tx_eintr\": %" PRIu64 ",\n", r->tx.tx_eintr);
    fprintf(fp, "    \"tx_errors\": %" PRIu64 ",\n", r->tx.tx_errors);
    fprintf(fp, "    \"rx_eagain\": %" PRIu64 ",\n", r->rx_eagain);
    fprintf(fp, "    \"rx_eintr\": %" PRIu64 ",\n", r->rx_eintr);
    fprintf(fp, "    \"poll_eintr\": %" PRIu64 "\n", r->poll_eintr);
    fprintf(fp, "  },\n");

    fprintf(fp, "  \"txn\": {\n");
    fprintf(fp, "    \"requests_sent\": %" PRIu64 ",\n", r->txn.requests_sent);
    fprintf(fp, "    \"responses_matched\": %" PRIu64 ",\n", r->txn.responses_matched);
    fprintf(fp, "    \"timeouts\": %" PRIu64 ",\n", r->txn.timeouts);
    fprintf(fp, "    \"late_responses\": %" PRIu64 ",\n", r->txn.late_responses);
    fprintf(fp, "    \"duplicate_responses\": %" PRIu64 ",\n", r->txn.duplicate_responses);
    fprintf(fp, "    \"unexpected_responses\": %" PRIu64 ",\n", r->txn.unexpected_responses);
    fprintf(fp, "    \"last_rtt_ms\": %" PRId64 ",\n", r->txn.last_rtt_ms);
    fprintf(fp, "    \"max_rtt_ms\": %" PRId64 "\n", r->txn.max_rtt_ms);
    fprintf(fp, "  }\n");
    fputs("}\n", fp);

    int write_err = ferror(fp);
    if (fclose(fp) != 0 || write_err != 0) {
        return -1;
    }
    return 0;
}

int proto_diag_replay_file(const char *path,
                           size_t chunk_size,
                           int verbose,
                           proto_diag_report_t *report)
{
    if (path == NULL || path[0] == '\0' || report == NULL) {
        return -1;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }

    memset(report, 0, sizeof(*report));
    report->mode = "replay";
    report->source = path;
    report->exit_reason = "normal";
    report->txn.last_rtt_ms = -1;
    report->txn.max_rtt_ms = -1;

    proto_parser_t parser;
    proto_parser_init(&parser);

    uint8_t buf[4096];
    size_t step = (chunk_size == 0u || chunk_size > sizeof(buf)) ? sizeof(buf) : chunk_size;

    while (1) {
        size_t n = fread(buf, 1u, step, fp);
        if (n > 0u) {
            report->rx_bytes += (uint64_t)n;
            for (size_t i = 0u; i < n; i++) {
                proto_frame_t frame;
                int ret = proto_parser_feed_byte(&parser, buf[i], &frame);
                if (ret == 1) {
                    if (frame.type == PROTO_TYPE_TELEMETRY) {
                        report->telemetry_frames++;
                        power_telemetry_t t;
                        if (proto_decode_telemetry(frame.payload, frame.len, &t) == PROTO_OK) {
                            if (verbose) {
                                printf("[REPLAY][RX] seq=%u V=%u mV I=%u mA T=%.1f C (%u bytes) P=%.2f W\n",
                                       frame.seq, t.voltage_mv, t.current_ma,
                                       t.temp_deci_c / 10.0, frame.len,
                                       (double)t.voltage_mv * t.current_ma / 1000000.0);
                            }
                        } else {
                            report->telemetry_decode_errors++;
                            if (verbose) {
                                fprintf(stderr, "[REPLAY] Failed to decode telemetry (seq=%u, len=%u)\n",
                                        frame.seq, frame.len);
                            }
                        }
                    } else if (frame.type == PROTO_TYPE_QUERY) {
                        report->query_frames++;
                        if (verbose) {
                            printf("[REPLAY][RX] seq=%u QUERY (%u bytes)\n", frame.seq, frame.len);
                        }
                    } else if (frame.type == PROTO_TYPE_RESPONSE) {
                        report->response_frames++;
                        if (verbose) {
                            if (frame.len == 6u) {
                                power_telemetry_t t;
                                if (proto_decode_telemetry(frame.payload, frame.len, &t) == PROTO_OK) {
                                    printf("[REPLAY][RX] seq=%u RESPONSE V=%u mV I=%u mA T=%.1f C (%u bytes)\n",
                                           frame.seq, t.voltage_mv, t.current_ma,
                                           t.temp_deci_c / 10.0, frame.len);
                                }
                            } else {
                                printf("[REPLAY][RX] seq=%u RESPONSE (%u bytes)\n", frame.seq, frame.len);
                            }
                        }
                    } else {
                        report->unknown_type_frames++;
                        if (verbose) {
                            fprintf(stderr, "[REPLAY] Unknown frame type: %u (seq=%u)\n",
                                    frame.type, frame.seq);
                        }
                    }
                }
            }
        }
        if (n < step) {
            if (ferror(fp)) {
                int saved = errno;
                fclose(fp);
                errno = saved;
                return -1;
            }
            break;
        }
    }

    fclose(fp);
    (void)proto_parser_finish(&parser);
    report->parser = parser.stats;
    return 0;
}

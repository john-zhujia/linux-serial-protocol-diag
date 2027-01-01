#include "diag_gateway.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace {

bool parse_i64_range(const char *s, int64_t lo, int64_t hi, int64_t *out) {
    if (!s || *s == '\0') return false;
    errno = 0;
    char *end = nullptr;
    long long v = std::strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') return false;
    if (v < lo || v > hi) return false;
    *out = static_cast<int64_t>(v);
    return true;
}

void print_usage(const char *prog) {
    std::cerr << "Usage: " << prog << " --port <serial_or_pty> [options]\n"
              << "Options:\n"
              << "  --port <dev>              Serial / PTY device path (required)\n"
              << "  --baud <rate>             Baud rate (default: 115200)\n"
              << "  --tcp-bind <ip>           TCP bind IP (default: 127.0.0.1)\n"
              << "  --tcp-port <port>         TCP listen port, 0=ephemeral (default: 9100)\n"
              << "  --no-tcp                  Disable TCP broadcast server\n"
              << "  --tcp-format <json|raw>   TCP stream format (default: json)\n"
              << "  --ipc-sock <path>         Unix Domain Socket path (default: /tmp/serial-diagd.sock)\n"
              << "  --ipc-idle-ms <ms>        Idle timeout ms to evict stalled IPC clients (default: 2000)\n"
              << "  --max-client-queue <B>    Per-client bounded TX buffer bytes (default: 8192)\n"
              << "  --slow-policy <policy>    drop-oldest | disconnect (default: drop-oldest)\n"
              << "  --client-sndbuf <B>       Optional TCP SO_SNDBUF override (default: 0=OS default)\n"
              << "  --rsp-timeout <ms>        QUERY response timeout ms (default: 500)\n"
              << "  --tick-ms <ms>            timerfd tick interval ms (default: 50)\n"
              << "  --auto-query-ms <ms>      Optional periodic QUERY interval ms (default: 0=off)\n"
              << "  --report <path>           Write final gateway JSON report on exit\n";
}

} // namespace

int main(int argc, char **argv) {
    serial_diag::GatewayConfig cfg;
    cfg.tcp_port = 9100;
    cfg.ipc_socket_path = "/tmp/serial-diagd.sock";
    std::string report_path;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(1);
            }
            return argv[++i];
        };

        auto need_i64 = [&](const char *flag, int64_t lo, int64_t hi) -> int64_t {
            const char *raw = need_val(flag);
            int64_t v = 0;
            if (!parse_i64_range(raw, lo, hi, &v)) {
                std::cerr << "Invalid value for " << flag << ": '" << raw
                          << "' (expected " << lo << ".." << hi << ")\n";
                std::exit(1);
            }
            return v;
        };

        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--port") {
            cfg.serial_device = need_val("--port");
        } else if (arg == "--baud") {
            cfg.baud_rate = static_cast<int>(need_i64("--baud", 9600, 921600));
        } else if (arg == "--tcp-bind") {
            cfg.tcp_bind = need_val("--tcp-bind");
        } else if (arg == "--tcp-port") {
            cfg.tcp_port = static_cast<uint16_t>(need_i64("--tcp-port", 0, 65535));
        } else if (arg == "--no-tcp") {
            cfg.enable_tcp = false;
        } else if (arg == "--tcp-format") {
            std::string fmt = need_val("--tcp-format");
            if (fmt == "raw") {
                cfg.tcp_format = serial_diag::TcpFormat::RawBinary;
            } else if (fmt == "json") {
                cfg.tcp_format = serial_diag::TcpFormat::JsonLines;
            } else {
                std::cerr << "Invalid --tcp-format: '" << fmt << "' (expected json|raw)\n";
                return 1;
            }
        } else if (arg == "--ipc-sock") {
            cfg.ipc_socket_path = need_val("--ipc-sock");
        } else if (arg == "--ipc-idle-ms") {
            cfg.ipc_idle_timeout_ms = static_cast<int32_t>(need_i64("--ipc-idle-ms", 0, 3600000));
        } else if (arg == "--max-client-queue") {
            cfg.max_client_queue_bytes = static_cast<size_t>(need_i64("--max-client-queue", 64, 67108864));
        } else if (arg == "--slow-policy") {
            std::string p = need_val("--slow-policy");
            if (p == "disconnect") {
                cfg.slow_policy = serial_diag::SlowPolicyKind::DisconnectSlow;
            } else if (p == "drop-oldest") {
                cfg.slow_policy = serial_diag::SlowPolicyKind::DropOldest;
            } else {
                std::cerr << "Invalid --slow-policy: '" << p << "' (expected drop-oldest|disconnect)\n";
                return 1;
            }
        } else if (arg == "--client-sndbuf") {
            cfg.client_sndbuf_bytes = static_cast<int32_t>(need_i64("--client-sndbuf", 0, 16777216));
        } else if (arg == "--rsp-timeout") {
            cfg.rsp_timeout_ms = static_cast<int32_t>(need_i64("--rsp-timeout", 1, 600000));
        } else if (arg == "--tick-ms") {
            cfg.tick_ms = static_cast<int32_t>(need_i64("--tick-ms", 1, 60000));
        } else if (arg == "--auto-query-ms") {
            cfg.auto_query_ms = static_cast<int32_t>(need_i64("--auto-query-ms", 0, 3600000));
        } else if (arg == "--report") {
            report_path = need_val("--report");
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cfg.serial_device.empty()) {
        std::cerr << "Error: --port is required\n";
        print_usage(argv[0]);
        return 1;
    }

    serial_diag::DiagGateway gw(cfg);
    std::string err;
    if (!gw.start(-1, true, &err)) {
        std::cerr << "Failed to start serial-diagd: " << err << "\n";
        return 2;
    }

    std::cout << "[serial-diagd] READY port=" << cfg.serial_device
              << " tcp=" << (cfg.enable_tcp ? (cfg.tcp_bind + ":" + std::to_string(gw.bound_tcp_port())) : "off")
              << " ipc=" << (cfg.ipc_socket_path.empty() ? "off" : cfg.ipc_socket_path)
              << " slow_policy=" << (cfg.slow_policy == serial_diag::SlowPolicyKind::DisconnectSlow ? "disconnect" : "drop-oldest")
              << std::endl;

    gw.run();

    if (!report_path.empty()) {
        if (!gw.write_report_json(report_path)) {
            std::cerr << "[serial-diagd] WARNING: failed to write report: " << report_path << "\n";
        }
    }

    std::cout << "[serial-diagd] EXIT " << gw.build_stats_json() << std::endl;
    return 0;
}

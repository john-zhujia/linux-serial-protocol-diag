#include "diag_gateway.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace {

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

        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--port") {
            cfg.serial_device = need_val("--port");
        } else if (arg == "--baud") {
            cfg.baud_rate = std::atoi(need_val("--baud"));
        } else if (arg == "--tcp-bind") {
            cfg.tcp_bind = need_val("--tcp-bind");
        } else if (arg == "--tcp-port") {
            cfg.tcp_port = static_cast<uint16_t>(std::atoi(need_val("--tcp-port")));
        } else if (arg == "--no-tcp") {
            cfg.enable_tcp = false;
        } else if (arg == "--tcp-format") {
            std::string fmt = need_val("--tcp-format");
            cfg.tcp_format = (fmt == "raw") ? serial_diag::TcpFormat::RawBinary
                                            : serial_diag::TcpFormat::JsonLines;
        } else if (arg == "--ipc-sock") {
            cfg.ipc_socket_path = need_val("--ipc-sock");
        } else if (arg == "--ipc-idle-ms") {
            cfg.ipc_idle_timeout_ms = std::atoi(need_val("--ipc-idle-ms"));
        } else if (arg == "--max-client-queue") {
            cfg.max_client_queue_bytes = static_cast<size_t>(std::atoll(need_val("--max-client-queue")));
        } else if (arg == "--slow-policy") {
            std::string p = need_val("--slow-policy");
            cfg.slow_policy = (p == "disconnect") ? serial_diag::SlowPolicyKind::DisconnectSlow
                                                  : serial_diag::SlowPolicyKind::DropOldest;
        } else if (arg == "--client-sndbuf") {
            cfg.client_sndbuf_bytes = std::atoi(need_val("--client-sndbuf"));
        } else if (arg == "--rsp-timeout") {
            cfg.rsp_timeout_ms = std::atoi(need_val("--rsp-timeout"));
        } else if (arg == "--tick-ms") {
            cfg.tick_ms = std::atoi(need_val("--tick-ms"));
        } else if (arg == "--auto-query-ms") {
            cfg.auto_query_ms = std::atoi(need_val("--auto-query-ms"));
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

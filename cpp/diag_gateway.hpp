#pragma once

#include "epoll_reactor.hpp"
#include "unique_fd.hpp"

#include "../proto_io.h"
#include "../proto_txn.h"
#include "../protocol.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace serial_diag {

enum class TcpFormat {
    JsonLines, // One human/machine-readable JSON object per line
    RawBinary, // Exact framed binary protocol bytes
};

enum class SlowPolicyKind {
    DropOldest,     // Drop oldest queued message for that slow client only
    DisconnectSlow, // Immediately disconnect slow client to protect gateway
};

enum class BackpressureAction {
    Accept,
    DroppedOldest,
    DisconnectClient,
};

/**
 * Strategy pattern: pluggable per-client bounded-queue backpressure policy.
 */
class ISlowClientPolicy {
public:
    virtual ~ISlowClientPolicy() = default;
    virtual const char *name() const noexcept = 0;
    virtual BackpressureAction apply(std::deque<std::vector<uint8_t>> &queue,
                                     size_t &queued_bytes,
                                     size_t incoming_bytes,
                                     size_t max_bytes,
                                     uint64_t &dropped_frames_out) const = 0;
};

std::unique_ptr<ISlowClientPolicy> make_slow_client_policy(SlowPolicyKind kind);

struct GatewayConfig {
    std::string serial_device;   // e.g. "/dev/pts/4" or "/dev/ttyACM0" (empty if using injected fd)
    int baud_rate = 115200;
    std::string tcp_bind = "127.0.0.1";
    uint16_t tcp_port = 0;       // 0 = ephemeral port (retrievable via bound_tcp_port())
    bool enable_tcp = true;
    TcpFormat tcp_format = TcpFormat::JsonLines;

    std::string ipc_socket_path; // e.g. "/tmp/serial-diagd.sock" (empty disables IPC)
    int32_t ipc_idle_timeout_ms = 2000; // Evict stalled non-blocking IPC clients after idle timeout
    size_t max_client_queue_bytes = 8192;
    size_t max_tcp_clients = 64;
    size_t max_ipc_clients = 32;
    SlowPolicyKind slow_policy = SlowPolicyKind::DropOldest;

    int32_t rsp_timeout_ms = 500;
    int32_t tick_ms = 50;
    int32_t auto_query_ms = 0;   // > 0 periodically issues QUERY requests when IDLE
    int32_t client_sndbuf_bytes = 0; // > 0 applies SO_SNDBUF (for deterministic backpressure tests)
};

struct GatewayStats {
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    uint64_t telemetry_frames = 0;
    uint64_t query_frames = 0;
    uint64_t response_frames = 0;
    uint64_t unknown_frames = 0;

    uint64_t tcp_clients_total = 0;
    uint64_t tcp_clients_active = 0;
    uint64_t tcp_clients_rejected = 0;
    uint64_t tcp_frames_broadcast = 0;
    uint64_t tcp_bytes_sent = 0;
    uint64_t tcp_slow_drops = 0;
    uint64_t tcp_slow_disconnects = 0;

    uint64_t ipc_commands_served = 0;
    uint64_t ipc_clients_active = 0;
    uint64_t ipc_clients_rejected = 0;
    uint64_t ipc_idle_evictions = 0;
    uint64_t serial_hangups = 0;

    std::vector<int64_t> rtt_samples_ms;
    std::string exit_reason = "running";
};

/**
 * Observer interface for decoded serial protocol frames.
 */
class IFrameObserver {
public:
    virtual ~IFrameObserver() = default;
    virtual void on_frame(const proto_frame_t &frame,
                          const uint8_t *raw_bytes,
                          size_t raw_len,
                          int64_t now_ms) = 0;
};

/**
 * Linux epoll-based serial communication daemon & remote diagnostics gateway.
 * 100% non-blocking single-threaded Reactor across serial/PTY, multi-client TCP,
 * async Unix Domain Socket IPC sessions, timerfd, and signalfd.
 */
class DiagGateway {
public:
    explicit DiagGateway(GatewayConfig cfg);
    ~DiagGateway();

    DiagGateway(const DiagGateway &) = delete;
    DiagGateway &operator=(const DiagGateway &) = delete;

    bool start(int injected_serial_fd = -1,
               bool install_signals = true,
               std::string *err_out = nullptr);

    void run();
    int step(int timeout_ms);
    void stop(const std::string &reason = "requested");

    void add_observer(IFrameObserver *obs);

    bool trigger_query(uint8_t *out_seq = nullptr, std::string *err_out = nullptr);

    uint16_t bound_tcp_port() const noexcept { return bound_tcp_port_; }
    const std::string &ipc_socket_path() const noexcept { return cfg_.ipc_socket_path; }

    std::string build_stats_json() const;
    bool write_report_json(const std::string &path) const;

    const GatewayStats &stats() const noexcept { return stats_; }
    const proto_parser_stats_t &parser_stats() const noexcept { return parser_.stats; }
    const proto_txn_stats_t &txn_stats() const noexcept { return txn_.stats; }
    const EpollReactor &reactor() const noexcept { return reactor_; }

private:
    struct TcpClient {
        UniqueFd fd;
        std::deque<std::vector<uint8_t>> tx_queue;
        size_t queued_bytes = 0;
        size_t front_offset = 0;
        bool epollout_armed = false;
    };

    /**
     * 100% non-blocking async Unix Domain Socket IPC session managed by EpollReactor.
     * Supports fragmented command arrival, bounded RX guard, dynamic EPOLLOUT, and idle eviction
     * so a stalled IPC client NEVER blocks the single-threaded event loop!
     */
    struct IpcClient {
        UniqueFd fd;
        std::string rx_buf;
        std::string tx_buf;
        size_t tx_offset = 0;
        bool epollout_armed = false;
        bool close_after_flush = false;
        bool shutdown_after_flush = false;
        int64_t last_active_ms = 0;
    };

    bool open_serial_device(std::string *err_out);
    bool setup_tcp_listener(std::string *err_out);
    bool setup_ipc_listener(std::string *err_out);

    void on_serial_events(uint32_t events);
    void on_serial_readable();
    bool on_serial_writable();
    void update_serial_epoll_events();

    void handle_decoded_frame(const proto_frame_t &frame, int64_t now_ms);
    void broadcast_frame_to_tcp(const proto_frame_t &frame,
                                const uint8_t *raw,
                                size_t raw_len,
                                int64_t now_ms);

    void on_tcp_accept();
    void on_tcp_client_events(int client_fd, uint32_t events);
    bool flush_tcp_client(int client_fd, bool defer_close = false);
    void close_tcp_client(int client_fd, bool due_to_slow);

    void on_ipc_accept();
    void on_ipc_client_events(int client_fd, uint32_t events);
    void flush_ipc_client(int client_fd);
    void close_ipc_client(int client_fd, bool due_to_idle);
    std::string process_ipc_command(const std::string &cmd_line, bool *want_shutdown);

    void on_timer_tick();

    GatewayConfig cfg_;
    EpollReactor reactor_;
    std::unique_ptr<ISlowClientPolicy> slow_policy_;

    UniqueFd serial_fd_;
    UniqueFd idle_fd_; // Reserved /dev/null fd for EMFILE/ENFILE accept4 drain pattern
    bool serial_is_tty_ = false;
    bool serial_epollout_armed_ = false;
    UniqueFd tcp_listen_fd_;
    uint16_t bound_tcp_port_ = 0;
    UniqueFd ipc_lock_fd_;
    std::string ipc_lock_path_;
    UniqueFd ipc_listen_fd_;
    bool ipc_path_created_ = false;

    proto_parser_t parser_ {};
    proto_tx_buf_t tx_buf_ {};
    proto_txn_t txn_ {};
    uint8_t next_query_seq_ = 1;
    bool pending_query_tx_ = false;
    uint8_t pending_query_seq_ = 0;

    int64_t started_at_ms_ = 0;
    int64_t last_auto_query_ms_ = 0;
    size_t rtt_write_idx_ = 0;

    GatewayStats stats_ {};
    std::unordered_map<int, std::unique_ptr<TcpClient>> tcp_clients_;
    std::unordered_map<int, std::unique_ptr<IpcClient>> ipc_clients_;
    std::vector<IFrameObserver *> observers_;
};

} // namespace serial_diag

#include "diag_gateway.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

namespace serial_diag {

namespace {

constexpr size_t kMaxIpcRxBytes = 4096u;
constexpr size_t kMaxRttSamples = 8192u;

class DropOldestPolicy final : public ISlowClientPolicy {
public:
    const char *name() const noexcept override { return "drop-oldest"; }
    BackpressureAction apply(std::deque<std::vector<uint8_t>> &queue,
                             size_t &queued_bytes,
                             size_t incoming_bytes,
                             size_t max_bytes,
                             uint64_t &dropped_frames_out) const override {
        if (incoming_bytes > max_bytes) {
            ++dropped_frames_out;
            return BackpressureAction::DroppedOldest;
        }
        bool dropped = false;
        while (!queue.empty() && queued_bytes > max_bytes - incoming_bytes) {
            queued_bytes -= queue.front().size();
            queue.pop_front();
            ++dropped_frames_out;
            dropped = true;
        }
        return dropped ? BackpressureAction::DroppedOldest : BackpressureAction::Accept;
    }
};

class DisconnectSlowPolicy final : public ISlowClientPolicy {
public:
    const char *name() const noexcept override { return "disconnect"; }
    BackpressureAction apply(std::deque<std::vector<uint8_t>> & /*queue*/,
                             size_t &queued_bytes,
                             size_t incoming_bytes,
                             size_t max_bytes,
                             uint64_t & /*dropped_frames_out*/) const override {
        if (incoming_bytes > max_bytes || queued_bytes > max_bytes - incoming_bytes) {
            return BackpressureAction::DisconnectClient;
        }
        return BackpressureAction::Accept;
    }
};

bool baud_to_speed(int baud, speed_t *out) {
    switch (baud) {
        case 9600:   *out = B9600;   return true;
        case 19200:  *out = B19200;  return true;
        case 38400:  *out = B38400;  return true;
        case 57600:  *out = B57600;  return true;
        case 115200: *out = B115200; return true;
#ifdef B230400
        case 230400: *out = B230400; return true;
#endif
#ifdef B460800
        case 460800: *out = B460800; return true;
#endif
#ifdef B921600
        case 921600: *out = B921600; return true;
#endif
        default:     return false;
    }
}

double compute_percentile(const std::vector<int64_t> &samples, double p) {
    if (samples.empty()) return -1.0;
    std::vector<int64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1);
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    if (lo == hi) return static_cast<double>(sorted[lo]);
    double frac = idx - static_cast<double>(lo);
    return static_cast<double>(sorted[lo]) * (1.0 - frac) + static_cast<double>(sorted[hi]) * frac;
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                    out += hex;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // namespace

std::unique_ptr<ISlowClientPolicy> make_slow_client_policy(SlowPolicyKind kind) {
    if (kind == SlowPolicyKind::DisconnectSlow) {
        return std::make_unique<DisconnectSlowPolicy>();
    }
    return std::make_unique<DropOldestPolicy>();
}

DiagGateway::DiagGateway(GatewayConfig cfg)
    : cfg_(std::move(cfg)),
      slow_policy_(make_slow_client_policy(cfg_.slow_policy)) {
    proto_parser_init(&parser_);
    proto_tx_init(&tx_buf_);
    int32_t timeout = cfg_.rsp_timeout_ms > 0 ? cfg_.rsp_timeout_ms : 500;
    (void)proto_txn_init(&txn_, timeout);
}

DiagGateway::~DiagGateway() {
    std::vector<int> fds;
    fds.reserve(tcp_clients_.size() + ipc_clients_.size());
    for (const auto &kv : tcp_clients_) fds.push_back(kv.first);
    for (const auto &kv : ipc_clients_) fds.push_back(kv.first);
    for (int fd : fds) reactor_.del_fd(fd);
    tcp_clients_.clear();
    ipc_clients_.clear();

    if (serial_fd_.valid()) {
        reactor_.del_fd(serial_fd_.get());
        serial_fd_.reset();
    }
    if (tcp_listen_fd_.valid()) {
        reactor_.del_fd(tcp_listen_fd_.get());
        tcp_listen_fd_.reset();
    }
    if (ipc_listen_fd_.valid()) {
        reactor_.del_fd(ipc_listen_fd_.get());
        ipc_listen_fd_.reset();
    }
    if (ipc_path_created_ && !cfg_.ipc_socket_path.empty()) {
        (void)::unlink(cfg_.ipc_socket_path.c_str());
        ipc_path_created_ = false;
    }
    // Unlink lockfile while still holding LOCK_EX to close concurrent restart inode races
    if (!ipc_lock_path_.empty()) {
        (void)::unlink(ipc_lock_path_.c_str());
        ipc_lock_path_.clear();
    }
    if (ipc_lock_fd_.valid()) {
        (void)::flock(ipc_lock_fd_.get(), LOCK_UN);
        ipc_lock_fd_.reset();
    }
}

bool DiagGateway::open_serial_device(std::string *err_out) {
    speed_t spd = B115200;
    if (!baud_to_speed(cfg_.baud_rate, &spd)) {
        if (err_out) *err_out = "unsupported baud rate: " + std::to_string(cfg_.baud_rate);
        return false;
    }
    int fd = ::open(cfg_.serial_device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (err_out) *err_out = "open serial '" + cfg_.serial_device + "' failed: " + std::strerror(errno);
        return false;
    }
    struct termios tio {};
    if (::tcgetattr(fd, &tio) == 0) {
        ::cfmakeraw(&tio);
        ::cfsetispeed(&tio, spd);
        ::cfsetospeed(&tio, spd);
        tio.c_cflag &= ~static_cast<tcflag_t>(CSTOPB | CRTSCTS);
        tio.c_cflag |= (CLOCAL | CREAD);
        tio.c_cc[VMIN] = 0;
        tio.c_cc[VTIME] = 0;
        if (::tcsetattr(fd, TCSANOW, &tio) < 0) {
            int e = errno;
            ::close(fd);
            if (err_out) *err_out = std::string("tcsetattr failed: ") + std::strerror(e);
            return false;
        }
    }
    serial_fd_.reset(fd);
    return true;
}

bool DiagGateway::setup_tcp_listener(std::string *err_out) {
    int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        if (err_out) *err_out = std::string("tcp socket failed: ") + std::strerror(errno);
        return false;
    }
    int opt = 1;
    (void)::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.tcp_port);
    if (::inet_pton(AF_INET, cfg_.tcp_bind.c_str(), &addr.sin_addr) != 1) {
        ::close(lfd);
        if (err_out) *err_out = "invalid tcp_bind address: " + cfg_.tcp_bind;
        return false;
    }
    if (::bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        int e = errno;
        ::close(lfd);
        if (err_out) *err_out = std::string("tcp bind failed: ") + std::strerror(e);
        return false;
    }
    if (::listen(lfd, 32) < 0) {
        int e = errno;
        ::close(lfd);
        if (err_out) *err_out = std::string("tcp listen failed: ") + std::strerror(e);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(lfd, reinterpret_cast<struct sockaddr *>(&addr), &len) == 0) {
        bound_tcp_port_ = ntohs(addr.sin_port);
    }
    tcp_listen_fd_.reset(lfd);
    return reactor_.add_fd(tcp_listen_fd_.get(), EPOLLIN, [this](uint32_t ev) {
        if (ev & EPOLLIN) on_tcp_accept();
    });
}

bool DiagGateway::setup_ipc_listener(std::string *err_out) {
    if (cfg_.ipc_socket_path.size() >= sizeof(sockaddr_un::sun_path)) {
        if (err_out) *err_out = "ipc_socket_path too long";
        return false;
    }
    // Acquire non-blocking exclusive flock on <sock>.lock BEFORE unlinking any stale .sock
    // so launching a second daemon never hijacks a running daemon's live Unix socket!
    std::string lock_path = cfg_.ipc_socket_path + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd < 0) {
        if (err_out) *err_out = "open ipc lockfile failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (::flock(lfd, LOCK_EX | LOCK_NB) < 0) {
        int e = errno;
        ::close(lfd);
        if (err_out) {
            *err_out = (e == EWOULDBLOCK)
                ? ("another serial-diagd instance already owns " + cfg_.ipc_socket_path)
                : (std::string("flock failed: ") + std::strerror(e));
        }
        return false;
    }
    ipc_lock_fd_.reset(lfd);
    ipc_lock_path_ = lock_path;

    (void)::unlink(cfg_.ipc_socket_path.c_str());

    int ufd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (ufd < 0) {
        if (err_out) *err_out = std::string("unix socket failed: ") + std::strerror(errno);
        return false;
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, cfg_.ipc_socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(ufd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        int e = errno;
        ::close(ufd);
        if (err_out) *err_out = std::string("unix bind failed: ") + std::strerror(e);
        return false;
    }
    ipc_path_created_ = true;
    (void)::chmod(cfg_.ipc_socket_path.c_str(), 0600);
    if (::listen(ufd, 16) < 0) {
        int e = errno;
        ::close(ufd);
        if (err_out) *err_out = std::string("unix listen failed: ") + std::strerror(e);
        return false;
    }
    ipc_listen_fd_.reset(ufd);
    return reactor_.add_fd(ipc_listen_fd_.get(), EPOLLIN, [this](uint32_t ev) {
        if (ev & EPOLLIN) on_ipc_accept();
    });
}

bool DiagGateway::start(int injected_serial_fd, bool install_signals, std::string *err_out) {
    (void)::signal(SIGPIPE, SIG_IGN);

    // Adopt injected_serial_fd upfront so ownership is consistent across all error paths.
    if (injected_serial_fd >= 0) {
        (void)set_nonblocking_cloexec(injected_serial_fd);
        serial_fd_.reset(injected_serial_fd);
    }

    if (!reactor_.init(err_out)) {
        return false;
    }

    idle_fd_.reset(::open("/dev/null", O_RDONLY | O_CLOEXEC));

    if (!serial_fd_.valid()) {
        if (!cfg_.serial_device.empty()) {
            if (!open_serial_device(err_out)) {
                return false;
            }
        } else {
            if (err_out) *err_out = "neither serial_device nor injected_serial_fd provided";
            return false;
        }
    }

    if (!reactor_.add_fd(serial_fd_.get(), EPOLLIN, [this](uint32_t ev) { on_serial_events(ev); })) {
        if (err_out) *err_out = "failed to add serial fd to epoll";
        return false;
    }
    serial_is_tty_ = (::isatty(serial_fd_.get()) == 1);

    if (cfg_.enable_tcp) {
        if (!setup_tcp_listener(err_out)) return false;
    }
    if (!cfg_.ipc_socket_path.empty()) {
        if (!setup_ipc_listener(err_out)) return false;
    }

    int32_t tick = cfg_.tick_ms > 0 ? cfg_.tick_ms : 50;
    if (!reactor_.set_periodic_timer(tick, [this](uint64_t) { on_timer_tick(); })) {
        if (err_out) *err_out = "failed to setup timerfd";
        return false;
    }

    if (install_signals) {
        if (!reactor_.install_signal_handler([this](int signo) {
                stop(signo == SIGTERM ? "sigterm" : "sigint");
            })) {
            if (err_out) *err_out = "failed to setup signalfd";
            return false;
        }
    }

    started_at_ms_ = monotonic_now_ms();
    last_auto_query_ms_ = started_at_ms_;
    stats_.exit_reason = "running";
    return true;
}

void DiagGateway::run() {
    reactor_.run(-1);
    (void)proto_parser_finish(&parser_);
}

int DiagGateway::step(int timeout_ms) {
    return reactor_.step(timeout_ms);
}

void DiagGateway::stop(const std::string &reason) {
    stats_.exit_reason = reason;
    reactor_.stop();
}

void DiagGateway::add_observer(IFrameObserver *obs) {
    if (obs) observers_.push_back(obs);
}

void DiagGateway::update_serial_epoll_events() {
    if (!serial_fd_.valid()) return;
    bool need_out = proto_tx_has_pending(&tx_buf_) != 0;
    if (need_out != serial_epollout_armed_) {
        uint32_t ev = EPOLLIN | (need_out ? EPOLLOUT : 0U);
        (void)reactor_.mod_fd(serial_fd_.get(), ev);
        serial_epollout_armed_ = need_out;
    }
}

bool DiagGateway::trigger_query(uint8_t *out_seq, std::string *err_out) {
    if (!serial_fd_.valid()) {
        if (err_out) *err_out = "serial_closed";
        return false;
    }
    int64_t now_ms = monotonic_now_ms();
    (void)proto_txn_check_timeout(&txn_, now_ms, nullptr);

    if (proto_tx_has_pending(&tx_buf_) || !proto_txn_can_send(&txn_)) {
        if (err_out) *err_out = "txn_busy";
        return false;
    }

    proto_frame_t req {};
    req.version = PROTO_VERSION;
    req.type = PROTO_TYPE_QUERY;
    req.seq = next_query_seq_++;
    req.len = 0;

    uint8_t wire[PROTO_MAX_FRAME_LEN];
    size_t wire_len = 0;
    if (proto_encode_frame(&req, wire, sizeof(wire), &wire_len) != PROTO_OK) {
        if (err_out) *err_out = "encode_failed";
        return false;
    }
    if (proto_tx_load(&tx_buf_, wire, wire_len) != 0) {
        if (err_out) *err_out = "tx_busy";
        return false;
    }

    pending_query_tx_ = true;
    pending_query_seq_ = req.seq;
    if (out_seq) *out_seq = req.seq;

    if (!on_serial_writable()) {
        if (err_out) *err_out = "serial_tx_error";
        return false;
    }
    return true;
}

void DiagGateway::on_serial_events(uint32_t events) {
    if (events & EPOLLIN) {
        on_serial_readable();
    }
    if ((events & EPOLLOUT) && serial_fd_.valid()) {
        (void)on_serial_writable();
    }
    if ((events & (EPOLLHUP | EPOLLERR)) && serial_fd_.valid()) {
        ++stats_.serial_hangups;
        reactor_.del_fd(serial_fd_.get());
        serial_fd_.reset();
        serial_epollout_armed_ = false;
        stop("serial_hangup");
    }
}

void DiagGateway::on_serial_readable() {
    uint8_t buf[512];
    for (;;) {
        ssize_t n = ::read(serial_fd_.get(), buf, sizeof(buf));
        if (n > 0) {
            stats_.rx_bytes += static_cast<uint64_t>(n);
            int64_t now_ms = monotonic_now_ms();
            (void)proto_txn_check_timeout(&txn_, now_ms, nullptr);
            for (ssize_t i = 0; i < n; ++i) {
                proto_frame_t frame {};
                int rc = proto_parser_feed_byte(&parser_, buf[i], &frame);
                if (rc == 1) {
                    handle_decoded_frame(frame, now_ms);
                }
            }
            continue;
        }
        if (n == 0) {
            if (serial_is_tty_) {
                return;
            }
            ++stats_.serial_hangups;
            reactor_.del_fd(serial_fd_.get());
            serial_fd_.reset();
            serial_epollout_armed_ = false;
            stop("serial_eof");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        // Fatal read error (EIO, ENODEV, ENXIO on USB-serial unplug, EBADF, etc.)
        ++stats_.serial_hangups;
        reactor_.del_fd(serial_fd_.get());
        serial_fd_.reset();
        serial_epollout_armed_ = false;
        stop("serial_hangup");
        return;
    }
}

bool DiagGateway::on_serial_writable() {
    if (!serial_fd_.valid() || !proto_tx_has_pending(&tx_buf_)) {
        update_serial_epoll_events();
        return true;
    }
    size_t written_now = 0;
    int st = proto_tx_flush(&tx_buf_, serial_fd_.get(), nullptr, &written_now);
    stats_.tx_bytes += written_now;
    if (st == PROTO_TX_ERR) {
        // Clear pending TX state immediately to prevent EPOLLOUT 100% CPU livelock or txn wedge
        proto_tx_init(&tx_buf_);
        pending_query_tx_ = false;
        ++stats_.serial_hangups;
        if (serial_fd_.valid()) {
            reactor_.del_fd(serial_fd_.get());
            serial_fd_.reset();
            serial_epollout_armed_ = false;
        }
        stop("serial_tx_error");
        return false;
    }
    if (st == PROTO_TX_COMPLETE && pending_query_tx_) {
        (void)proto_txn_start_request(&txn_, pending_query_seq_, monotonic_now_ms());
        pending_query_tx_ = false;
    }
    update_serial_epoll_events();
    return true;
}

void DiagGateway::handle_decoded_frame(const proto_frame_t &frame, int64_t now_ms) {
    uint8_t raw[PROTO_MAX_FRAME_LEN];
    size_t raw_len = 0;
    (void)proto_encode_frame(&frame, raw, sizeof(raw), &raw_len);

    if (frame.type == PROTO_TYPE_TELEMETRY) {
        ++stats_.telemetry_frames;
    } else if (frame.type == PROTO_TYPE_QUERY) {
        ++stats_.query_frames;
    } else if (frame.type == PROTO_TYPE_RESPONSE) {
        ++stats_.response_frames;
        int64_t rtt_ms = -1;
        int res = proto_txn_on_response(&txn_, frame.seq, now_ms, &rtt_ms);
        if (res == PROTO_RSP_MATCHED && rtt_ms >= 0) {
            if (stats_.rtt_samples_ms.size() < kMaxRttSamples) {
                stats_.rtt_samples_ms.push_back(rtt_ms);
            } else {
                stats_.rtt_samples_ms[rtt_write_idx_] = rtt_ms;
                rtt_write_idx_ = (rtt_write_idx_ + 1) % kMaxRttSamples;
            }
        }
    } else {
        ++stats_.unknown_frames;
    }

    for (IFrameObserver *obs : observers_) {
        obs->on_frame(frame, raw, raw_len, now_ms);
    }

    if (!tcp_clients_.empty()) {
        broadcast_frame_to_tcp(frame, raw, raw_len, now_ms);
    }
}

void DiagGateway::broadcast_frame_to_tcp(const proto_frame_t &frame,
                                         const uint8_t *raw,
                                         size_t raw_len,
                                         int64_t now_ms) {
    std::vector<uint8_t> payload;
    if (cfg_.tcp_format == TcpFormat::RawBinary) {
        payload.assign(raw, raw + raw_len);
    } else {
        std::ostringstream oss;
        oss << "{\"ts_ms\":" << now_ms
            << ",\"type\":" << static_cast<unsigned>(frame.type)
            << ",\"seq\":" << static_cast<unsigned>(frame.seq)
            << ",\"len\":" << static_cast<unsigned>(frame.len);
        power_telemetry_t t {};
        if ((frame.type == PROTO_TYPE_TELEMETRY || frame.type == PROTO_TYPE_RESPONSE) &&
            proto_decode_telemetry(frame.payload, frame.len, &t) == PROTO_OK) {
            oss << ",\"voltage_mv\":" << t.voltage_mv
                << ",\"current_ma\":" << t.current_ma
                << ",\"temp_deci_c\":" << t.temp_deci_c;
        }
        oss << "}\n";
        std::string s = oss.str();
        payload.assign(s.begin(), s.end());
    }

    std::vector<int> to_disconnect_slow;
    std::vector<int> to_close_err;
    for (auto &kv : tcp_clients_) {
        int cfd = kv.first;
        TcpClient &client = *kv.second;

        bool had_partial_front = (!client.tx_queue.empty() && client.front_offset > 0);
        std::vector<uint8_t> saved_front;
        if (had_partial_front) {
            saved_front = std::move(client.tx_queue.front());
            client.tx_queue.pop_front();
            client.queued_bytes -= saved_front.size();
        }

        uint64_t dropped = 0;
        size_t effective_limit = cfg_.max_client_queue_bytes;
        if (had_partial_front && effective_limit > saved_front.size()) {
            effective_limit -= saved_front.size();
        } else if (had_partial_front) {
            effective_limit = 0;
        }

        BackpressureAction act = slow_policy_->apply(
            client.tx_queue, client.queued_bytes, payload.size(), effective_limit, dropped);

        if (had_partial_front) {
            client.queued_bytes += saved_front.size();
            client.tx_queue.push_front(std::move(saved_front));
        }

        stats_.tcp_slow_drops += dropped;
        if (act == BackpressureAction::DisconnectClient) {
            to_disconnect_slow.push_back(cfd);
            continue;
        }

        if (payload.size() <= cfg_.max_client_queue_bytes &&
            client.queued_bytes <= cfg_.max_client_queue_bytes - payload.size()) {
            client.queued_bytes += payload.size();
            client.tx_queue.push_back(payload);
            ++stats_.tcp_frames_broadcast;
            // Defer erase until AFTER range-for finishes so tcp_clients_ iterator is NEVER invalidated!
            if (!flush_tcp_client(cfd, /*defer_close=*/true)) {
                to_close_err.push_back(cfd);
            }
        }
    }

    for (int cfd : to_disconnect_slow) {
        close_tcp_client(cfd, true);
    }
    for (int cfd : to_close_err) {
        close_tcp_client(cfd, false);
    }
}

void DiagGateway::on_tcp_accept() {
    for (;;) {
        struct sockaddr_in peer {};
        socklen_t len = sizeof(peer);
        int cfd = ::accept4(tcp_listen_fd_.get(),
                            reinterpret_cast<struct sockaddr *>(&peer),
                            &len,
                            SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if ((errno == EMFILE || errno == ENFILE) && idle_fd_.valid()) {
                idle_fd_.reset();
                int drop_fd = ::accept4(tcp_listen_fd_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (drop_fd >= 0) ::close(drop_fd);
                idle_fd_.reset(::open("/dev/null", O_RDONLY | O_CLOEXEC));
                ++stats_.tcp_clients_rejected;
            }
            break;
        }
        if (cfg_.max_tcp_clients > 0 && tcp_clients_.size() >= cfg_.max_tcp_clients) {
            ::close(cfd);
            ++stats_.tcp_clients_rejected;
            continue;
        }
        int nodelay = 1;
        (void)::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        if (cfg_.client_sndbuf_bytes > 0) {
            (void)::setsockopt(cfd, SOL_SOCKET, SO_SNDBUF,
                               &cfg_.client_sndbuf_bytes, sizeof(cfg_.client_sndbuf_bytes));
        }

        auto client = std::make_unique<TcpClient>();
        client->fd.reset(cfd);
        if (!reactor_.add_fd(cfd, EPOLLIN | EPOLLRDHUP,
                             [this, cfd](uint32_t ev) { on_tcp_client_events(cfd, ev); })) {
            continue;
        }
        tcp_clients_.emplace(cfd, std::move(client));
        ++stats_.tcp_clients_total;
        stats_.tcp_clients_active = tcp_clients_.size();
    }
}

void DiagGateway::on_tcp_client_events(int client_fd, uint32_t events) {
    if (events & EPOLLIN) {
        char sink[256];
        for (;;) {
            ssize_t n = ::recv(client_fd, sink, sizeof(sink), MSG_DONTWAIT);
            if (n > 0) continue;
            if (n == 0) {
                close_tcp_client(client_fd, false);
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_tcp_client(client_fd, false);
            return;
        }
    }
    if (events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
        close_tcp_client(client_fd, false);
        return;
    }
    if (events & EPOLLOUT) {
        flush_tcp_client(client_fd);
    }
}

bool DiagGateway::flush_tcp_client(int client_fd, bool defer_close) {
    auto it = tcp_clients_.find(client_fd);
    if (it == tcp_clients_.end()) return false;
    TcpClient &client = *it->second;

    while (!client.tx_queue.empty()) {
        const auto &front = client.tx_queue.front();
        const uint8_t *ptr = front.data() + client.front_offset;
        size_t rem = front.size() - client.front_offset;
        ssize_t n = ::send(client_fd, ptr, rem, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            stats_.tcp_bytes_sent += static_cast<uint64_t>(n);
            client.front_offset += static_cast<size_t>(n);
            if (client.front_offset >= front.size()) {
                client.queued_bytes -= front.size();
                client.tx_queue.pop_front();
                client.front_offset = 0;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!client.epollout_armed) {
                (void)reactor_.mod_fd(client_fd, EPOLLIN | EPOLLRDHUP | EPOLLOUT);
                client.epollout_armed = true;
            }
            return true;
        }
        if (!defer_close) {
            close_tcp_client(client_fd, false);
        }
        return false;
    }

    if (client.epollout_armed) {
        (void)reactor_.mod_fd(client_fd, EPOLLIN | EPOLLRDHUP);
        client.epollout_armed = false;
    }
    return true;
}

void DiagGateway::close_tcp_client(int client_fd, bool due_to_slow) {
    auto it = tcp_clients_.find(client_fd);
    if (it == tcp_clients_.end()) return;
    reactor_.del_fd(client_fd);
    tcp_clients_.erase(it);
    stats_.tcp_clients_active = tcp_clients_.size();
    if (due_to_slow) {
        ++stats_.tcp_slow_disconnects;
    }
}

/* ==================== 100% Non-Blocking Async Unix Socket IPC ==================== */

void DiagGateway::on_ipc_accept() {
    for (;;) {
        int cfd = ::accept4(ipc_listen_fd_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if ((errno == EMFILE || errno == ENFILE) && idle_fd_.valid()) {
                idle_fd_.reset();
                int drop_fd = ::accept4(ipc_listen_fd_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (drop_fd >= 0) ::close(drop_fd);
                idle_fd_.reset(::open("/dev/null", O_RDONLY | O_CLOEXEC));
                ++stats_.ipc_clients_rejected;
            }
            break;
        }
        if (cfg_.max_ipc_clients > 0 && ipc_clients_.size() >= cfg_.max_ipc_clients) {
            ::close(cfd);
            ++stats_.ipc_clients_rejected;
            continue;
        }
        auto client = std::make_unique<IpcClient>();
        client->fd.reset(cfd);
        client->last_active_ms = monotonic_now_ms();
        if (!reactor_.add_fd(cfd, EPOLLIN | EPOLLRDHUP,
                             [this, cfd](uint32_t ev) { on_ipc_client_events(cfd, ev); })) {
            continue;
        }
        ipc_clients_.emplace(cfd, std::move(client));
        stats_.ipc_clients_active = ipc_clients_.size();
    }
}

void DiagGateway::on_ipc_client_events(int client_fd, uint32_t events) {
    auto it = ipc_clients_.find(client_fd);
    if (it == ipc_clients_.end()) return;
    IpcClient &client = *it->second;

    // Once a request has been parsed and a reply queued (close_after_flush), stop reading
    // so half-closed clients (shutdown(SHUT_WR)) still receive their queued reply and
    // pipelined commands cannot cause unbounded tx_buf growth!
    if ((events & EPOLLIN) && !client.close_after_flush) {
        char buf[512];
        for (;;) {
            ssize_t n = ::recv(client_fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                client.last_active_ms = monotonic_now_ms();
                if (client.rx_buf.size() + static_cast<size_t>(n) > kMaxIpcRxBytes) {
                    close_ipc_client(client_fd, false);
                    return;
                }
                client.rx_buf.append(buf, static_cast<size_t>(n));

                // Process first complete newline-delimited command
                size_t nl = client.rx_buf.find('\n');
                if (nl != std::string::npos) {
                    std::string cmd = client.rx_buf.substr(0, nl);
                    client.rx_buf.erase(0, nl + 1);
                    while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == ' ')) {
                        cmd.pop_back();
                    }
                    bool want_shutdown = false;
                    std::string reply = process_ipc_command(cmd, &want_shutdown) + "\n";
                    client.tx_buf.append(reply);
                    client.close_after_flush = true;
                    if (want_shutdown) {
                        client.shutdown_after_flush = true;
                    }
                    flush_ipc_client(client_fd);
                    return; // client may already be closed & erased after flush
                }
                continue;
            }
            if (n == 0) {
                // Support half-closed clients that sent a command without trailing '\n' (e.g. printf STATUS | nc -U)
                if (!client.rx_buf.empty() && client.tx_buf.empty()) {
                    std::string cmd = client.rx_buf;
                    client.rx_buf.clear();
                    while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == ' ')) {
                        cmd.pop_back();
                    }
                    if (!cmd.empty()) {
                        bool want_shutdown = false;
                        std::string reply = process_ipc_command(cmd, &want_shutdown) + "\n";
                        client.tx_buf.append(reply);
                        client.close_after_flush = true;
                        if (want_shutdown) client.shutdown_after_flush = true;
                        flush_ipc_client(client_fd);
                        return;
                    }
                }
                close_ipc_client(client_fd, false);
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_ipc_client(client_fd, false);
            return;
        }
    }

    if (events & EPOLLOUT) {
        flush_ipc_client(client_fd);
        if (ipc_clients_.find(client_fd) == ipc_clients_.end()) return;
    }

    if (events & (EPOLLHUP | EPOLLERR)) {
        close_ipc_client(client_fd, false);
        return;
    }
    if ((events & EPOLLRDHUP) && !ipc_clients_[client_fd]->close_after_flush) {
        close_ipc_client(client_fd, false);
    }
}

void DiagGateway::flush_ipc_client(int client_fd) {
    auto it = ipc_clients_.find(client_fd);
    if (it == ipc_clients_.end()) return;
    IpcClient &client = *it->second;

    while (client.tx_offset < client.tx_buf.size()) {
        const char *ptr = client.tx_buf.data() + client.tx_offset;
        size_t rem = client.tx_buf.size() - client.tx_offset;
        ssize_t n = ::send(client_fd, ptr, rem, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            client.last_active_ms = monotonic_now_ms();
            client.tx_offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!client.epollout_armed) {
                uint32_t mask = client.close_after_flush
                                    ? static_cast<uint32_t>(EPOLLOUT)
                                    : static_cast<uint32_t>(EPOLLIN | EPOLLRDHUP | EPOLLOUT);
                (void)reactor_.mod_fd(client_fd, mask);
                client.epollout_armed = true;
            }
            return;
        }
        close_ipc_client(client_fd, false);
        return;
    }

    // All reply bytes flushed!
    bool do_close = client.close_after_flush;
    bool do_shutdown = client.shutdown_after_flush;
    client.tx_buf.clear();
    client.tx_offset = 0;
    if (client.epollout_armed) {
        (void)reactor_.mod_fd(client_fd, EPOLLIN | EPOLLRDHUP);
        client.epollout_armed = false;
    }
    if (do_close) {
        close_ipc_client(client_fd, false);
    } else if (do_shutdown) {
        stop("ipc_shutdown");
    }
}

void DiagGateway::close_ipc_client(int client_fd, bool due_to_idle) {
    auto it = ipc_clients_.find(client_fd);
    if (it == ipc_clients_.end()) return;
    bool do_shutdown = it->second->shutdown_after_flush;
    reactor_.del_fd(client_fd);
    ipc_clients_.erase(it);
    stats_.ipc_clients_active = ipc_clients_.size();
    if (due_to_idle) {
        ++stats_.ipc_idle_evictions;
    }
    if (do_shutdown) {
        stop("ipc_shutdown");
    }
}

std::string DiagGateway::process_ipc_command(const std::string &cmd_line, bool *want_shutdown) {
    ++stats_.ipc_commands_served;
    if (want_shutdown) *want_shutdown = false;
    if (cmd_line == "STATUS" || cmd_line == "STATS_JSON") {
        return build_stats_json();
    }
    if (cmd_line == "QUERY") {
        uint8_t seq = 0;
        std::string err;
        if (trigger_query(&seq, &err)) {
            return "{\"ok\":true,\"cmd\":\"QUERY\",\"seq\":" + std::to_string(seq) + "}";
        }
        return "{\"ok\":false,\"cmd\":\"QUERY\",\"error\":\"" + json_escape(err) + "\"}";
    }
    if (cmd_line == "RESET_STATS") {
        // Zero only statistics counters without disturbing mid-frame serial parser state!
        std::memset(&parser_.stats, 0, sizeof(parser_.stats));
        stats_.telemetry_frames = 0;
        stats_.query_frames = 0;
        stats_.response_frames = 0;
        stats_.unknown_frames = 0;
        stats_.tcp_frames_broadcast = 0;
        stats_.tcp_slow_drops = 0;
        stats_.rtt_samples_ms.clear();
        rtt_write_idx_ = 0;
        return "{\"ok\":true,\"cmd\":\"RESET_STATS\"}";
    }
    if (cmd_line == "SHUTDOWN") {
        if (want_shutdown) *want_shutdown = true;
        return "{\"ok\":true,\"cmd\":\"SHUTDOWN\"}";
    }
    return "{\"ok\":false,\"error\":\"unknown_command\",\"supported\":[\"STATUS\",\"QUERY\",\"RESET_STATS\",\"SHUTDOWN\"]}";
}

void DiagGateway::on_timer_tick() {
    int64_t now_ms = monotonic_now_ms();
    (void)proto_txn_check_timeout(&txn_, now_ms, nullptr);

    // Evict stalled IPC clients without ever blocking the Reactor
    if (cfg_.ipc_idle_timeout_ms > 0 && !ipc_clients_.empty()) {
        std::vector<int> stale;
        for (const auto &kv : ipc_clients_) {
            if (now_ms - kv.second->last_active_ms >= cfg_.ipc_idle_timeout_ms) {
                stale.push_back(kv.first);
            }
        }
        for (int fd : stale) {
            close_ipc_client(fd, true);
        }
    }

    if (cfg_.auto_query_ms > 0 && (now_ms - last_auto_query_ms_) >= cfg_.auto_query_ms) {
        if (trigger_query(nullptr, nullptr)) {
            last_auto_query_ms_ = now_ms;
        }
    }
}

std::string DiagGateway::build_stats_json() const {
    int64_t now_ms = monotonic_now_ms();
    int64_t uptime_ms = started_at_ms_ > 0 ? (now_ms - started_at_ms_) : 0;
    double rtt_avg = -1.0;
    if (!stats_.rtt_samples_ms.empty()) {
        double sum = 0.0;
        for (int64_t v : stats_.rtt_samples_ms) sum += static_cast<double>(v);
        rtt_avg = sum / static_cast<double>(stats_.rtt_samples_ms.size());
    }
    double rtt_p50 = compute_percentile(stats_.rtt_samples_ms, 50.0);
    double rtt_p95 = compute_percentile(stats_.rtt_samples_ms, 95.0);
    double rtt_p99 = compute_percentile(stats_.rtt_samples_ms, 99.0);

    std::ostringstream oss;
    oss << "{"
        << "\"ok\":true,"
        << "\"exit_reason\":\"" << json_escape(stats_.exit_reason) << "\","
        << "\"uptime_ms\":" << uptime_ms << ","
        << "\"rss_kb\":" << read_process_rss_kb() << ","
        << "\"slow_policy\":\"" << slow_policy_->name() << "\","
        << "\"bound_tcp_port\":" << bound_tcp_port_ << ","
        << "\"epoll_wait_calls\":" << reactor_.epoll_wait_calls() << ","
        << "\"epoll_events_dispatched\":" << reactor_.epoll_events_dispatched() << ","
        << "\"rx_bytes\":" << stats_.rx_bytes << ","
        << "\"tx_bytes\":" << stats_.tx_bytes << ","
        << "\"frames\":{"
        << "\"valid\":" << parser_.stats.valid_frames << ","
        << "\"telemetry\":" << stats_.telemetry_frames << ","
        << "\"query\":" << stats_.query_frames << ","
        << "\"response\":" << stats_.response_frames << ","
        << "\"garbage_bytes\":" << parser_.stats.garbage_bytes << ","
        << "\"crc_errors\":" << parser_.stats.crc_errors << ","
        << "\"bad_ver_errors\":" << parser_.stats.bad_ver_errors << ","
        << "\"bad_len_errors\":" << parser_.stats.bad_len_errors << ","
        << "\"truncated_frames\":" << parser_.stats.truncated_frames
        << "},"
        << "\"txn\":{"
        << "\"requests_sent\":" << txn_.stats.requests_sent << ","
        << "\"responses_matched\":" << txn_.stats.responses_matched << ","
        << "\"timeouts\":" << txn_.stats.timeouts << ","
        << "\"late_responses\":" << txn_.stats.late_responses << ","
        << "\"duplicate_responses\":" << txn_.stats.duplicate_responses << ","
        << "\"unexpected_responses\":" << txn_.stats.unexpected_responses << ","
        << "\"rtt_avg_ms\":" << rtt_avg << ","
        << "\"rtt_p50_ms\":" << rtt_p50 << ","
        << "\"rtt_p95_ms\":" << rtt_p95 << ","
        << "\"rtt_p99_ms\":" << rtt_p99 << ","
        << "\"rtt_max_ms\":" << txn_.stats.max_rtt_ms
        << "},"
        << "\"tcp\":{"
        << "\"clients_total\":" << stats_.tcp_clients_total << ","
        << "\"clients_active\":" << stats_.tcp_clients_active << ","
        << "\"clients_rejected\":" << stats_.tcp_clients_rejected << ","
        << "\"frames_broadcast\":" << stats_.tcp_frames_broadcast << ","
        << "\"bytes_sent\":" << stats_.tcp_bytes_sent << ","
        << "\"slow_drops\":" << stats_.tcp_slow_drops << ","
        << "\"slow_disconnects\":" << stats_.tcp_slow_disconnects
        << "},"
        << "\"ipc\":{"
        << "\"commands_served\":" << stats_.ipc_commands_served << ","
        << "\"clients_active\":" << stats_.ipc_clients_active << ","
        << "\"clients_rejected\":" << stats_.ipc_clients_rejected << ","
        << "\"idle_evictions\":" << stats_.ipc_idle_evictions
        << "}"
        << "}";
    return oss.str();
}

bool DiagGateway::write_report_json(const std::string &path) const {
    std::ofstream ofs(path);
    if (!ofs) return false;
    ofs << build_stats_json() << "\n";
    return static_cast<bool>(ofs);
}

} // namespace serial_diag

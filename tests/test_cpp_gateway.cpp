#include "diag_gateway.hpp"

#include <arpa/inet.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace serial_diag;

namespace {

std::vector<uint8_t> make_telemetry_wire(uint8_t seq, uint16_t mv, uint16_t ma, int16_t temp_deci) {
    power_telemetry_t t {mv, ma, temp_deci};
    proto_frame_t f {};
    f.version = PROTO_VERSION;
    f.type = PROTO_TYPE_TELEMETRY;
    f.seq = seq;
    assert(proto_encode_telemetry(&t, f.payload, sizeof(f.payload), &f.len) == PROTO_OK);

    uint8_t buf[PROTO_MAX_FRAME_LEN];
    size_t out_len = 0;
    assert(proto_encode_frame(&f, buf, sizeof(buf), &out_len) == PROTO_OK);
    return std::vector<uint8_t>(buf, buf + out_len);
}

std::vector<uint8_t> make_response_wire(uint8_t seq, uint16_t mv, uint16_t ma, int16_t temp_deci) {
    power_telemetry_t t {mv, ma, temp_deci};
    proto_frame_t f {};
    f.version = PROTO_VERSION;
    f.type = PROTO_TYPE_RESPONSE;
    f.seq = seq;
    assert(proto_encode_telemetry(&t, f.payload, sizeof(f.payload), &f.len) == PROTO_OK);

    uint8_t buf[PROTO_MAX_FRAME_LEN];
    size_t out_len = 0;
    assert(proto_encode_frame(&f, buf, sizeof(buf), &out_len) == PROTO_OK);
    return std::vector<uint8_t>(buf, buf + out_len);
}

int connect_tcp_loopback(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    return fd;
}

void test_unique_fd_raii() {
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    int raw0 = sv[0];
    {
        UniqueFd a(sv[0]);
        UniqueFd b(std::move(a));
        assert(!a.valid());
        assert(b.valid() && b.get() == raw0);
    }
    // raw0 must now be closed -> write to peer or fcntl on raw0 must fail with EBADF
    assert(::fcntl(raw0, F_GETFD) < 0);
    ::close(sv[1]);
    std::cout << "[PASS] test_unique_fd_raii\n";
}

void test_slow_client_policies() {
    auto drop_pol = make_slow_client_policy(SlowPolicyKind::DropOldest);
    std::deque<std::vector<uint8_t>> q;
    size_t qb = 0;
    uint64_t drops = 0;

    for (int i = 0; i < 4; ++i) {
        std::vector<uint8_t> chunk(30, static_cast<uint8_t>(i));
        auto act = drop_pol->apply(q, qb, chunk.size(), 64, drops);
        assert(act == BackpressureAction::Accept || act == BackpressureAction::DroppedOldest);
        q.push_back(chunk);
        qb += chunk.size();
    }
    assert(qb <= 64);
    assert(drops == 2);
    assert(q.front()[0] == 2);

    auto disc_pol = make_slow_client_policy(SlowPolicyKind::DisconnectSlow);
    uint64_t drops2 = 0;
    auto act2 = disc_pol->apply(q, qb, 30, 64, drops2);
    assert(act2 == BackpressureAction::DisconnectClient);
    std::cout << "[PASS] test_slow_client_policies\n";
}

class CountingObserver final : public IFrameObserver {
public:
    void on_frame(const proto_frame_t &frame, const uint8_t *, size_t, int64_t) override {
        ++count;
        last_seq = frame.seq;
        last_type = frame.type;
    }
    int count = 0;
    uint8_t last_seq = 0;
    uint8_t last_type = 0;
};

void test_gateway_observer_tcp_ipc_and_txn() {
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    UniqueFd dev_peer(sv[1]);

    std::string ipc_path = "/tmp/test_serial_diagd_" + std::to_string(::getpid()) + ".sock";
    GatewayConfig cfg;
    cfg.tcp_bind = "127.0.0.1";
    cfg.tcp_port = 0;
    cfg.enable_tcp = true;
    cfg.tcp_format = TcpFormat::JsonLines;
    cfg.ipc_socket_path = ipc_path;
    cfg.rsp_timeout_ms = 200;
    cfg.tick_ms = 20;

    DiagGateway gw(cfg);
    CountingObserver obs;
    gw.add_observer(&obs);

    std::string err;
    assert(gw.start(sv[0], false, &err));
    assert(gw.bound_tcp_port() > 0);

    // Connect 2 concurrent TCP subscribers
    UniqueFd c1(connect_tcp_loopback(gw.bound_tcp_port()));
    UniqueFd c2(connect_tcp_loopback(gw.bound_tcp_port()));
    assert(set_nonblocking_cloexec(c1.get()));
    assert(set_nonblocking_cloexec(c2.get()));
    for (int i = 0; i < 4; ++i) gw.step(10);
    assert(gw.stats().tcp_clients_active == 2);

    // Inject AA AA 55 false SOF + 1 valid telemetry frame (-5.5 C)
    auto wire = make_telemetry_wire(7, 28100, 1450, -55);
    std::vector<uint8_t> stream;
    stream.push_back(0xAA);
    stream.insert(stream.end(), wire.begin(), wire.end());
    assert(::write(dev_peer.get(), stream.data(), stream.size()) == static_cast<ssize_t>(stream.size()));
    for (int i = 0; i < 4; ++i) gw.step(10);

    assert(obs.count == 1 && obs.last_seq == 7 && obs.last_type == PROTO_TYPE_TELEMETRY);
    assert(gw.parser_stats().garbage_bytes == 1);
    assert(gw.stats().tcp_frames_broadcast == 2);

    // Verify both TCP clients received JSON with negative temperature -55
    char buf1[512] = {}, buf2[512] = {};
    ssize_t n1 = ::recv(c1.get(), buf1, sizeof(buf1) - 1, 0);
    ssize_t n2 = ::recv(c2.get(), buf2, sizeof(buf2) - 1, 0);
    assert(n1 > 0 && n2 > 0);
    assert(std::string(buf1).find("\"temp_deci_c\":-55") != std::string::npos);
    assert(std::string(buf2).find("\"voltage_mv\":28100") != std::string::npos);

    // Trigger QUERY directly and verify device peer receives QUERY frame, then send RESPONSE
    uint8_t qseq = 0;
    assert(gw.trigger_query(&qseq, &err));
    assert(qseq == 1);
    for (int i = 0; i < 3; ++i) gw.step(5);

    uint8_t rx_query[64] = {};
    ssize_t qn = ::read(dev_peer.get(), rx_query, sizeof(rx_query));
    assert(qn > 0);
    proto_frame_t decoded_q {};
    assert(proto_decode_frame(rx_query, static_cast<size_t>(qn), &decoded_q) == PROTO_OK);
    assert(decoded_q.type == PROTO_TYPE_QUERY && decoded_q.seq == 1);

    auto rsp_wire = make_response_wire(1, 28200, 1500, 235);
    assert(::write(dev_peer.get(), rsp_wire.data(), rsp_wire.size()) == static_cast<ssize_t>(rsp_wire.size()));
    for (int i = 0; i < 4; ++i) gw.step(10);

    assert(gw.txn_stats().requests_sent == 1);
    assert(gw.txn_stats().responses_matched == 1);
    assert(gw.stats().rtt_samples_ms.size() == 1);

    // Verify Unix Domain Socket IPC STATUS (using non-blocking client + step loop)
    // Fork-free: open non-blocking UDS client, drive gw.step() so single-thread test responds cleanly
    {
        int ufd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        assert(ufd >= 0);
        UniqueFd ipc_cli(ufd);
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, ipc_path.c_str(), sizeof(addr.sun_path) - 1);
        int rc = ::connect(ipc_cli.get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
        assert(rc == 0 || errno == EINPROGRESS);
        const char *cmd = "STATUS\n";
        (void)::send(ipc_cli.get(), cmd, std::strlen(cmd), 0);
        for (int i = 0; i < 5; ++i) gw.step(10);
        char reply[2048] = {};
        ssize_t rn = ::recv(ipc_cli.get(), reply, sizeof(reply) - 1, 0);
        assert(rn > 0);
        std::string rstr(reply);
        assert(rstr.find("\"ok\":true") != std::string::npos);
        assert(rstr.find("\"responses_matched\":1") != std::string::npos);
        assert(rstr.find("\"clients_active\":2") != std::string::npos);
    }

    // Verify RSS reader works on Linux
    assert(read_process_rss_kb() > 0);
    std::cout << "[PASS] test_gateway_observer_tcp_ipc_and_txn (rss=" << read_process_rss_kb() << " KiB)\n";
}

void test_async_ipc_fragmented_and_zero_blocking() {
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    UniqueFd dev_peer(sv[1]);

    std::string ipc_path = "/tmp/test_serial_async_ipc_" + std::to_string(::getpid()) + ".sock";
    GatewayConfig cfg;
    cfg.enable_tcp = false;
    cfg.ipc_socket_path = ipc_path;
    cfg.ipc_idle_timeout_ms = 120;
    cfg.tick_ms = 20;

    DiagGateway gw(cfg);
    CountingObserver obs;
    gw.add_observer(&obs);
    std::string err;
    assert(gw.start(sv[0], false, &err));

    auto connect_uds = [&]() -> int {
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        assert(fd >= 0);
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, ipc_path.c_str(), sizeof(addr.sun_path) - 1);
        int rc = ::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
        assert(rc == 0 || errno == EINPROGRESS);
        return fd;
    };

    // 1. Hostile stalled IPC client connects and NEVER sends a newline
    UniqueFd stalled(connect_uds());
    for (int i = 0; i < 3; ++i) gw.step(5);
    assert(gw.stats().ipc_clients_active == 1);

    // 2. Fragmented IPC client sends "ST" then later "ATUS\n" while stalled client is still open
    UniqueFd frag(connect_uds());
    (void)::send(frag.get(), "ST", 2, 0);
    for (int i = 0; i < 3; ++i) gw.step(5);

    // 3. Serial telemetry must STILL flow with zero blocking despite stalled + half-packet IPC clients
    auto wire = make_telemetry_wire(42, 28300, 1200, 210);
    int64_t t0 = monotonic_now_ms();
    assert(::write(dev_peer.get(), wire.data(), wire.size()) == static_cast<ssize_t>(wire.size()));
    gw.step(50);
    int64_t dt = monotonic_now_ms() - t0;
    assert(obs.count == 1 && obs.last_seq == 42);
    assert(dt < 80); // Proves ZERO 200ms blocking stall!

    // 4. Complete fragmented command -> must receive full JSON reply immediately
    (void)::send(frag.get(), "ATUS\n", 5, 0);
    for (int i = 0; i < 5; ++i) gw.step(10);
    char reply[2048] = {};
    ssize_t rn = ::recv(frag.get(), reply, sizeof(reply) - 1, 0);
    assert(rn > 0 && std::string(reply).find("\"valid\":1") != std::string::npos);

    // 5. Drive timer ticks past 120 ms idle timeout -> stalled client must be cleanly evicted!
    int64_t deadline = monotonic_now_ms() + 400;
    while (monotonic_now_ms() < deadline && gw.stats().ipc_idle_evictions == 0) {
        gw.step(25);
    }
    assert(gw.stats().ipc_idle_evictions >= 1);
    assert(gw.stats().ipc_clients_active == 0);
    std::cout << "[PASS] test_async_ipc_fragmented_and_zero_blocking (serial_dt=" << dt
              << "ms, evicted=" << gw.stats().ipc_idle_evictions << ")\n";
}

void test_fuzz_100k_corrupted_stream() {
    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    UniqueFd dev_peer(sv[1]);

    GatewayConfig cfg;
    cfg.enable_tcp = false;
    cfg.tick_ms = 50;

    DiagGateway gw(cfg);
    CountingObserver obs;
    gw.add_observer(&obs);
    std::string err;
    assert(gw.start(sv[0], false, &err));

    // Deterministic xorshift32 PRNG generating 100,000+ bytes of hostile noise + mutated frames + 100 valid frames
    uint32_t rng = 0xCAFEBABEu;
    auto next_byte = [&]() -> uint8_t {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return static_cast<uint8_t>(rng & 0xFFu);
    };

    const int kValidFrames = 100;
    size_t total_fed = 0;
    for (int f = 0; f < kValidFrames; ++f) {
        std::vector<uint8_t> chunk;
        chunk.reserve(1100);
        // 1000 bytes of hostile noise avoiding accidental valid AA 55 01 frames + intentional AA AA 55 & bad headers
        for (int i = 0; i < 1000; ++i) {
            uint8_t b = next_byte();
            if (b == 0x55) b = 0x54; // keep random noise from matching accidental valid CRC frames
            chunk.push_back(b);
        }
        // Inject explicit bad version (ver=0x99), bad length (len=0x01FF > 256), bad CRC, and AA AA 55 prefix
        const uint8_t bad_ver[] = {0xAA, 0x55, 0x99, 0x01, 0x01, 0x00, 0x06};
        const uint8_t bad_len[] = {0xAA, 0x55, 0x01, 0x01, 0x01, 0x01, 0xFF};
        chunk.insert(chunk.end(), std::begin(bad_ver), std::end(bad_ver));
        chunk.insert(chunk.end(), std::begin(bad_len), std::end(bad_len));

        auto bad_crc = make_telemetry_wire(static_cast<uint8_t>(f), 28000, 1000, 0);
        bad_crc.back() ^= 0x55u;
        chunk.insert(chunk.end(), bad_crc.begin(), bad_crc.end());

        // Embed 1 valid frame preceded by false 0xAA sync byte
        chunk.push_back(0xAA);
        auto good = make_telemetry_wire(static_cast<uint8_t>(f), 28000 + f, 1000, -25);
        chunk.insert(chunk.end(), good.begin(), good.end());

        size_t off = 0;
        while (off < chunk.size()) {
            ssize_t n = ::write(dev_peer.get(), chunk.data() + off, chunk.size() - off);
            if (n > 0) {
                off += static_cast<size_t>(n);
            }
            gw.step(2);
        }
        total_fed += chunk.size();
    }
    for (int i = 0; i < 10 && obs.count < kValidFrames; ++i) gw.step(10);

    assert(total_fed >= 100000u);
    assert(obs.count == kValidFrames);
    assert(gw.parser_stats().valid_frames == static_cast<uint64_t>(kValidFrames));
    assert(gw.parser_stats().bad_ver_errors == static_cast<uint64_t>(kValidFrames));
    assert(gw.parser_stats().bad_len_errors == static_cast<uint64_t>(kValidFrames));
    assert(gw.parser_stats().crc_errors == static_cast<uint64_t>(kValidFrames));
    std::cout << "[PASS] test_fuzz_100k_corrupted_stream (fed=" << total_fed
              << " B, valid=" << obs.count
              << ", bad_ver=" << gw.parser_stats().bad_ver_errors
              << ", bad_len=" << gw.parser_stats().bad_len_errors
              << ", bad_crc=" << gw.parser_stats().crc_errors << ")\n";
}

} // namespace

int main() {
    test_unique_fd_raii();
    test_slow_client_policies();
    test_gateway_observer_tcp_ipc_and_txn();
    test_async_ipc_fragmented_and_zero_blocking();
    test_fuzz_100k_corrupted_stream();
    std::cout << "ALL C++17 GATEWAY UNIT TESTS PASSED\n";
    return 0;
}

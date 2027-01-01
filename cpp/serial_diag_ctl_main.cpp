#include "unique_fd.hpp"

#include <cerrno>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>

namespace {

void print_usage(const char *prog) {
    std::cerr << "Usage: " << prog << " [--sock <path>] <STATUS|QUERY|RESET_STATS|SHUTDOWN>\n";
}

} // namespace

int main(int argc, char **argv) {
    std::string sock_path = "/tmp/serial-diagd.sock";
    std::string cmd;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (a == "--sock") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --sock\n";
                return 1;
            }
            sock_path = argv[++i];
        } else if (cmd.empty()) {
            cmd = a;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cmd.empty()) {
        cmd = "STATUS";
    }
    if (sock_path.size() >= sizeof(sockaddr_un::sun_path)) {
        std::cerr << "Socket path too long\n";
        return 1;
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::cerr << "socket() failed: " << std::strerror(errno) << "\n";
        return 2;
    }
    serial_diag::UniqueFd conn(fd);

    struct timeval tv {};
    tv.tv_sec = 2;
    (void)::setsockopt(conn.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(conn.get(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);

    for (;;) {
        if (::connect(conn.get(), reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
            break;
        }
        if (errno == EINTR) continue;
        std::cerr << "connect('" << sock_path << "') failed: " << std::strerror(errno) << "\n";
        return 3;
    }

    std::string wire = cmd + "\n";
    size_t sent = 0;
    while (sent < wire.size()) {
        ssize_t n = ::send(conn.get(), wire.data() + sent, wire.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        std::cerr << "send() failed: " << std::strerror(errno) << "\n";
        return 4;
    }

    constexpr size_t kMaxRespBytes = 65536u;
    std::string resp;
    char buf[1024];
    for (;;) {
        ssize_t n = ::recv(conn.get(), buf, sizeof(buf), 0);
        if (n > 0) {
            size_t prev_len = resp.size();
            size_t take = static_cast<size_t>(n);
            if (prev_len + take > kMaxRespBytes) {
                std::cerr << "recv() response exceeded " << kMaxRespBytes << " bytes\n";
                return 5;
            }
            resp.append(buf, take);
            if (resp.find('\n', prev_len) != std::string::npos) break;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            std::cerr << "recv() failed: " << std::strerror(errno) << "\n";
            return 5;
        }
    }

    if (resp.empty()) {
        std::cerr << "recv() got empty response (peer closed)\n";
        return 5;
    }

    std::cout << resp;
    if (resp.back() != '\n') {
        std::cout << "\n";
    }
    return 0;
}

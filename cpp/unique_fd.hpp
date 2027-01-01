#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <utility>

namespace serial_diag {

/**
 * RAII file descriptor wrapper (Rule of Five: non-copyable, movable).
 * Prevents fd leaks across error paths and exceptions without runtime overhead.
 */
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() noexcept { reset(); }

    UniqueFd(const UniqueFd &) = delete;
    UniqueFd &operator=(const UniqueFd &) = delete;

    UniqueFd(UniqueFd &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd &operator=(UniqueFd &&other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.fd_, -1));
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    int release() noexcept { return std::exchange(fd_, -1); }

    void reset(int new_fd = -1) noexcept {
        if (fd_ == new_fd) return;
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

inline bool set_nonblocking_cloexec(int fd) noexcept {
    if (fd < 0) return false;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags < 0) return false;
    if (::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) return false;
    return true;
}

inline int64_t monotonic_now_ms() noexcept {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

inline int64_t monotonic_now_us() noexcept {
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + static_cast<int64_t>(ts.tv_nsec) / 1000LL;
}

/**
 * Reads current resident set size (VmRSS) in KiB from /proc/self/status.
 * Returns -1 if unavailable.
 */
inline int64_t read_process_rss_kb() noexcept {
    std::FILE *fp = std::fopen("/proc/self/status", "r");
    if (!fp) return -1;
    char line[256];
    int64_t rss_kb = -1;
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        long long val = 0;
        if (std::sscanf(line, "VmRSS: %lld kB", &val) == 1) {
            rss_kb = static_cast<int64_t>(val);
            break;
        }
    }
    std::fclose(fp);
    return rss_kb;
}

} // namespace serial_diag

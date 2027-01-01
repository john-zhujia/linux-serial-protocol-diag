#pragma once

#include "unique_fd.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <sys/epoll.h>
#include <unordered_map>

namespace serial_diag {

/**
 * Single-threaded Linux epoll Reactor unifying:
 *  - Serial / PTY fd
 *  - TCP listener & multi-client sockets
 *  - Unix Domain Socket IPC control plane
 *  - timerfd (CLOCK_MONOTONIC periodic tick without sleep polling)
 *  - signalfd (synchronous SIGINT/SIGTERM delivery, zero async-signal traps)
 */
class EpollReactor {
public:
    using EventCallback = std::function<void(uint32_t events)>;

    EpollReactor() = default;
    ~EpollReactor();

    EpollReactor(const EpollReactor &) = delete;
    EpollReactor &operator=(const EpollReactor &) = delete;

    bool init(std::string *err_out = nullptr);

    bool add_fd(int fd, uint32_t events, EventCallback cb);
    bool mod_fd(int fd, uint32_t events);
    bool del_fd(int fd);

    /**
     * Installs a CLOCK_MONOTONIC periodic timerfd integrated into epoll.
     */
    bool set_periodic_timer(int32_t interval_ms, std::function<void(uint64_t expirations)> cb);

    /**
     * Blocks SIGINT/SIGTERM via sigprocmask and delivers them synchronously
     * through signalfd inside the epoll event loop.
     */
    bool install_signal_handler(std::function<void(int signo)> cb);

    /**
     * Runs one epoll_wait iteration (timeout_ms == -1 waits indefinitely).
     * Returns number of dispatched events, or -1 on fatal epoll error.
     */
    int step(int timeout_ms);

    /**
     * Runs event loop until stop() is called.
     */
    void run(int max_wait_ms = -1);
    void stop() noexcept { running_ = false; }
    bool is_running() const noexcept { return running_; }

    uint64_t epoll_wait_calls() const noexcept { return epoll_wait_calls_; }
    uint64_t epoll_events_dispatched() const noexcept { return epoll_events_dispatched_; }

private:
    struct FdEntry {
        int fd = -1;
        uint32_t events = 0;
        EventCallback cb;
    };

    UniqueFd epoll_fd_;
    UniqueFd timer_fd_;
    UniqueFd signal_fd_;
    bool signal_mask_installed_ = false;
    sigset_t old_sigmask_ {};
    bool running_ = false;

    uint64_t next_token_ = 1;
    uint64_t epoll_wait_calls_ = 0;
    uint64_t epoll_events_dispatched_ = 0;

    // Keyed by monotonic 64-bit generation token (stored in epoll_event.data.u64)
    // to eliminate ABA / stale-FD-reuse event dispatch within a single epoll_wait batch.
    std::unordered_map<uint64_t, FdEntry> entries_;
    std::unordered_map<int, uint64_t> fd_to_token_;
};

} // namespace serial_diag

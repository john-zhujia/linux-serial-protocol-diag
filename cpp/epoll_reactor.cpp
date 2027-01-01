#include "epoll_reactor.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <vector>

namespace serial_diag {

EpollReactor::~EpollReactor() {
    if (timer_fd_.valid()) {
        del_fd(timer_fd_.get());
        timer_fd_.reset();
    }
    if (signal_fd_.valid()) {
        // Drain any pending queued signals before unblocking so teardown never dies with 128+sig
        for (;;) {
            struct signalfd_siginfo info {};
            ssize_t n = ::read(signal_fd_.get(), &info, sizeof(info));
            if (n != static_cast<ssize_t>(sizeof(info))) break;
        }
        del_fd(signal_fd_.get());
        signal_fd_.reset();
    }
    if (signal_mask_installed_) {
        sigset_t unblock;
        sigemptyset(&unblock);
        if (sigismember(&old_sigmask_, SIGINT) == 0) sigaddset(&unblock, SIGINT);
        if (sigismember(&old_sigmask_, SIGTERM) == 0) sigaddset(&unblock, SIGTERM);
        (void)::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
        signal_mask_installed_ = false;
    }
}

bool EpollReactor::init(std::string *err_out) {
    if (timer_fd_.valid()) {
        del_fd(timer_fd_.get());
        timer_fd_.reset();
    }
    if (signal_fd_.valid()) {
        del_fd(signal_fd_.get());
        signal_fd_.reset();
    }
    entries_.clear();
    fd_to_token_.clear();

    int efd = ::epoll_create1(EPOLL_CLOEXEC);
    if (efd < 0) {
        if (err_out) *err_out = std::string("epoll_create1 failed: ") + std::strerror(errno);
        return false;
    }
    epoll_fd_.reset(efd);
    return true;
}

bool EpollReactor::add_fd(int fd, uint32_t events, EventCallback cb) {
    if (!epoll_fd_.valid() || fd < 0) return false;
    if (fd_to_token_.find(fd) != fd_to_token_.end()) return false;
    uint64_t token = next_token_++;
    struct epoll_event ev {};
    ev.events = events;
    ev.data.u64 = token;
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, fd, &ev) < 0) {
        return false;
    }
    fd_to_token_[fd] = token;
    entries_[token] = FdEntry{fd, events, std::move(cb)};
    return true;
}

bool EpollReactor::mod_fd(int fd, uint32_t events) {
    if (!epoll_fd_.valid() || fd < 0) return false;
    auto ft = fd_to_token_.find(fd);
    if (ft == fd_to_token_.end()) return false;
    auto it = entries_.find(ft->second);
    if (it == entries_.end()) return false;
    if (it->second.events == events) return true;
    struct epoll_event ev {};
    ev.events = events;
    ev.data.u64 = ft->second;
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_MOD, fd, &ev) < 0) {
        return false;
    }
    it->second.events = events;
    return true;
}

bool EpollReactor::del_fd(int fd) {
    if (!epoll_fd_.valid() || fd < 0) return false;
    auto ft = fd_to_token_.find(fd);
    if (ft != fd_to_token_.end()) {
        entries_.erase(ft->second);
        fd_to_token_.erase(ft);
    }
    // Ignore ENOENT/EBADF if fd was already closed
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_DEL, fd, nullptr) < 0) {
        if (errno != ENOENT && errno != EBADF) {
            return false;
        }
    }
    return true;
}

bool EpollReactor::set_periodic_timer(int32_t interval_ms,
                                      std::function<void(uint64_t expirations)> cb) {
    if (!epoll_fd_.valid() || interval_ms <= 0) return false;
    if (timer_fd_.valid()) {
        del_fd(timer_fd_.get());
        timer_fd_.reset();
    }
    UniqueFd tfd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    if (!tfd.valid()) return false;

    struct itimerspec spec {};
    spec.it_interval.tv_sec = interval_ms / 1000;
    spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000) * 1000000L;
    spec.it_value = spec.it_interval;
    if (::timerfd_settime(tfd.get(), 0, &spec, nullptr) < 0) {
        return false;
    }

    int raw_tfd = tfd.get();
    if (!add_fd(raw_tfd, EPOLLIN, [raw_tfd, cb = std::move(cb)](uint32_t events) {
            if (!(events & EPOLLIN)) return;
            uint64_t expirations = 0;
            ssize_t n = ::read(raw_tfd, &expirations, sizeof(expirations));
            if (n == static_cast<ssize_t>(sizeof(expirations)) && expirations > 0 && cb) {
                cb(expirations);
            }
        })) {
        return false;
    }
    timer_fd_ = std::move(tfd);
    return true;
}

bool EpollReactor::install_signal_handler(std::function<void(int signo)> cb) {
    if (!epoll_fd_.valid()) return false;
    if (signal_fd_.valid()) {
        del_fd(signal_fd_.get());
        signal_fd_.reset();
    }
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    bool newly_installed = !signal_mask_installed_;
    if (::pthread_sigmask(SIG_BLOCK, &mask, newly_installed ? &old_sigmask_ : nullptr) != 0) {
        return false;
    }

    UniqueFd sfd(::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));
    if (!sfd.valid()) {
        if (newly_installed) {
            sigset_t unblock;
            sigemptyset(&unblock);
            if (sigismember(&old_sigmask_, SIGINT) == 0) sigaddset(&unblock, SIGINT);
            if (sigismember(&old_sigmask_, SIGTERM) == 0) sigaddset(&unblock, SIGTERM);
            (void)::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
        }
        return false;
    }

    int raw_sfd = sfd.get();
    if (!add_fd(raw_sfd, EPOLLIN, [raw_sfd, cb = std::move(cb)](uint32_t events) {
            if (!(events & EPOLLIN)) return;
            for (;;) {
                struct signalfd_siginfo info {};
                ssize_t n = ::read(raw_sfd, &info, sizeof(info));
                if (n != static_cast<ssize_t>(sizeof(info))) {
                    break;
                }
                if (cb) cb(static_cast<int>(info.ssi_signo));
            }
        })) {
        if (newly_installed) {
            sigset_t unblock;
            sigemptyset(&unblock);
            if (sigismember(&old_sigmask_, SIGINT) == 0) sigaddset(&unblock, SIGINT);
            if (sigismember(&old_sigmask_, SIGTERM) == 0) sigaddset(&unblock, SIGTERM);
            (void)::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
        }
        return false;
    }
    signal_mask_installed_ = true;
    signal_fd_ = std::move(sfd);
    return true;
}

int EpollReactor::step(int timeout_ms) {
    if (!epoll_fd_.valid()) return -1;
    constexpr int kMaxEvents = 64;
    struct epoll_event evs[kMaxEvents];

    ++epoll_wait_calls_;
    int nfds = ::epoll_wait(epoll_fd_.get(), evs, kMaxEvents, timeout_ms);
    if (nfds < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }

    // Snapshot (token, events) before invoking so callbacks may safely close/reuse fds
    // without stale events from a closed fd ever dispatching to a newly accepted fd (ABA safe).
    std::vector<std::pair<uint64_t, uint32_t>> ready;
    ready.reserve(static_cast<size_t>(nfds));
    for (int i = 0; i < nfds; ++i) {
        uint64_t ready_tok = evs[i].data.u64;
        uint32_t ready_ev = evs[i].events;
        ready.emplace_back(ready_tok, ready_ev);
    }

    for (const auto &item : ready) {
        auto it = entries_.find(item.first);
        if (it == entries_.end()) continue;
        EventCallback cb = it->second.cb;
        ++epoll_events_dispatched_;
        if (cb) cb(item.second);
    }
    return nfds;
}

void EpollReactor::run(int max_wait_ms) {
    running_ = true;
    while (running_) {
        if (step(max_wait_ms) < 0) {
            break;
        }
    }
}

} // namespace serial_diag

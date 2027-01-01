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
        del_fd(signal_fd_.get());
        signal_fd_.reset();
    }
    if (signal_mask_installed_) {
        (void)::sigprocmask(SIG_SETMASK, &old_sigmask_, nullptr);
        signal_mask_installed_ = false;
    }
}

bool EpollReactor::init(std::string *err_out) {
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
    struct epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, fd, &ev) < 0) {
        return false;
    }
    entries_[fd] = FdEntry{events, std::move(cb)};
    return true;
}

bool EpollReactor::mod_fd(int fd, uint32_t events) {
    if (!epoll_fd_.valid() || fd < 0) return false;
    auto it = entries_.find(fd);
    if (it == entries_.end()) return false;
    if (it->second.events == events) return true;
    struct epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_MOD, fd, &ev) < 0) {
        return false;
    }
    it->second.events = events;
    return true;
}

bool EpollReactor::del_fd(int fd) {
    if (!epoll_fd_.valid() || fd < 0) return false;
    entries_.erase(fd);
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
    int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) return false;

    struct itimerspec spec {};
    spec.it_interval.tv_sec = interval_ms / 1000;
    spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000) * 1000000L;
    spec.it_value = spec.it_interval;
    if (::timerfd_settime(tfd, 0, &spec, nullptr) < 0) {
        ::close(tfd);
        return false;
    }

    timer_fd_.reset(tfd);
    int raw_tfd = timer_fd_.get();
    return add_fd(raw_tfd, EPOLLIN, [raw_tfd, cb = std::move(cb)](uint32_t events) {
        if (!(events & EPOLLIN)) return;
        uint64_t expirations = 0;
        ssize_t n = ::read(raw_tfd, &expirations, sizeof(expirations));
        if (n == static_cast<ssize_t>(sizeof(expirations)) && expirations > 0 && cb) {
            cb(expirations);
        }
    });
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
    if (::sigprocmask(SIG_BLOCK, &mask, signal_mask_installed_ ? nullptr : &old_sigmask_) < 0) {
        return false;
    }
    signal_mask_installed_ = true;

    int sfd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) return false;

    signal_fd_.reset(sfd);
    int raw_sfd = signal_fd_.get();
    return add_fd(raw_sfd, EPOLLIN, [raw_sfd, cb = std::move(cb)](uint32_t events) {
        if (!(events & EPOLLIN)) return;
        for (;;) {
            struct signalfd_siginfo info {};
            ssize_t n = ::read(raw_sfd, &info, sizeof(info));
            if (n != static_cast<ssize_t>(sizeof(info))) {
                break;
            }
            if (cb) cb(static_cast<int>(info.ssi_signo));
        }
    });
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

    // Snapshot callbacks before invoking so callbacks may safely add/del fds.
    std::vector<std::pair<int, uint32_t>> ready;
    ready.reserve(static_cast<size_t>(nfds));
    for (int i = 0; i < nfds; ++i) {
        int ready_fd = evs[i].data.fd;
        uint32_t ready_ev = evs[i].events;
        ready.emplace_back(ready_fd, ready_ev);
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

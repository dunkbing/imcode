#include "core_link.hpp"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_IPHONE)
CoreLink::CoreLink(int fd) : fd_(fd) {
    closed_ = true;
}
CoreLink::~CoreLink() = default;
void CoreLink::write(const std::string&) {}
std::vector<std::string> CoreLink::take() {
    return {};
}
#else
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

CoreLink::CoreLink(int fd) : fd_(fd) {
    signal(SIGPIPE, SIG_IGN);
    reader_ = std::thread([this] {
        std::string pending;
        char buf[65536];
        for (;;) {
            const ssize_t n = read(fd_, buf, sizeof buf);
            if (n <= 0) {
                break;
            }
            pending.append(buf, static_cast<size_t>(n));
            bool got = false;
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                {
                    std::lock_guard lock(mutex_);
                    lines_.push_back(pending.substr(0, nl));
                }
                pending.erase(0, nl + 1);
                got = true;
            }
            if (got && onArrive) {
                onArrive();
            }
        }
        closed_ = true;
        if (onArrive) {
            onArrive();
        }
    });
}

CoreLink::~CoreLink() {
    shutdown(fd_, SHUT_RDWR); // ends the read
    if (reader_.joinable()) {
        reader_.join();
    }
    close(fd_);
}

void CoreLink::write(const std::string& line) {
    const std::string out = line + "\n";
    for (size_t at = 0; at < out.size() && !closed_;) {
        const ssize_t n = ::write(fd_, out.data() + at, out.size() - at);
        if (n <= 0) {
            closed_ = true;
            return;
        }
        at += static_cast<size_t>(n);
    }
}

std::vector<std::string> CoreLink::take() {
    std::lock_guard lock(mutex_);
    return std::exchange(lines_, {});
}
#endif

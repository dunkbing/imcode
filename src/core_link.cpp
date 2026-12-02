#include "core_link.hpp"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE
CoreLink::CoreLink(std::intptr_t) {
    closed_ = true;
}
CoreLink::CoreLink(std::unique_ptr<acp::Transport> transport) : transport_(std::move(transport)) {
    closed_ = true;
}
CoreLink::~CoreLink() = default;
void CoreLink::write(const std::string&) {}
std::vector<std::string> CoreLink::take() {
    return {};
}
void CoreLink::start() {}
#else
#include <csignal>
#include "core_sock.hpp"

namespace {
    // lines over a connected socket
    class FdTransport : public acp::Transport {
    public:
        explicit FdTransport(sock::Handle fd) : fd_(fd) {}
        ~FdTransport() override { close(); }
        bool readLine(std::string& line) override {
            for (;;) {
                if (const size_t nl = pending_.find('\n'); nl != std::string::npos) {
                    line = pending_.substr(0, nl);
                    pending_.erase(0, nl + 1);
                    return true;
                }
                char buf[65536];
                const long n = sock::recvSome(fd_, buf, sizeof buf);
                if (n <= 0) {
                    return false;
                }
                pending_.append(buf, static_cast<size_t>(n));
            }
        }
        bool writeLine(const std::string& line) override {
            const std::string out = line + "\n";
            for (size_t at = 0; at < out.size();) {
                const long n = sock::sendSome(fd_, out.data() + at, out.size() - at);
                if (n <= 0) {
                    return false;
                }
                at += static_cast<size_t>(n);
            }
            return true;
        }
        void close() override {
            if (open_.exchange(false)) {
                sock::shutdownBoth(fd_); // ends a read in progress
                sock::closeHandle(fd_);
            }
        }
        [[nodiscard]] bool isOpen() const override { return open_; }

    private:
        sock::Handle fd_;
        std::atomic<bool> open_{true};
        std::string pending_;
    };
} // namespace

CoreLink::CoreLink(std::intptr_t fd) : transport_(std::make_unique<FdTransport>(fd)) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    start();
}

CoreLink::CoreLink(std::unique_ptr<acp::Transport> transport) : transport_(std::move(transport)) {
    start();
}

void CoreLink::start() {
    reader_ = std::thread([this] {
        std::string line;
        while (transport_->readLine(line)) {
            {
                std::lock_guard lock(mutex_);
                lines_.push_back(line);
            }
            if (onArrive) {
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
    transport_->close(); // ends the read
    if (reader_.joinable()) {
        reader_.join();
    }
}

void CoreLink::write(const std::string& line) {
    if (!closed_ && !transport_->writeLine(line)) {
        closed_ = true;
    }
}

std::vector<std::string> CoreLink::take() {
    std::lock_guard lock(mutex_);
    return std::exchange(lines_, {});
}
#endif

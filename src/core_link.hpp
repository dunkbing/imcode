#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// a window's line connection to a core: a reader thread collects what arrives, the ui thread
// takes it. shortcut: writes block (small lines on a local socket); a stalled core stalls the
// window until the socket closes
class CoreLink {
public:
    explicit CoreLink(int fd); // takes the socket
    ~CoreLink();
    CoreLink(const CoreLink&) = delete;
    CoreLink& operator=(const CoreLink&) = delete;

    void write(const std::string& line);
    std::vector<std::string> take();
    [[nodiscard]] bool closed() const { return closed_; }
    std::function<void()> onArrive; // from the reader thread: something is waiting

private:
    int fd_;
    std::atomic<bool> closed_{false};
    std::mutex mutex_;
    std::vector<std::string> lines_;
    std::thread reader_;
};

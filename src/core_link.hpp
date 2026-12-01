#pragma once

#include <acp/transport.hpp>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// a window's line connection to a core: a reader thread collects what arrives, the ui thread
// takes it. the lines travel over a transport: a local socket, or the stdio of
// `ssh host imcode-core --connect`. shortcut: writes block (small lines); a stalled core stalls
// the window until the connection closes
class CoreLink {
public:
    explicit CoreLink(std::intptr_t fd); // a connected socket, taken
    explicit CoreLink(std::unique_ptr<acp::Transport> transport);
    ~CoreLink();
    CoreLink(const CoreLink&) = delete;
    CoreLink& operator=(const CoreLink&) = delete;

    void write(const std::string& line);
    std::vector<std::string> take();
    [[nodiscard]] bool closed() const { return closed_; }
    std::function<void()> onArrive; // from the reader thread: something is waiting

private:
    void start();
    std::unique_ptr<acp::Transport> transport_;
    std::atomic<bool> closed_{false};
    std::mutex mutex_;
    std::vector<std::string> lines_;
    std::thread reader_;
};

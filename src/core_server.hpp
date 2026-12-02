#pragma once

#include <cstdint>
#include <filesystem>

// imcode --core: a process with no window that runs the threads of a data folder and serves
// them on a local socket (docs/core.md). imcode --stop: asks it to save and exit. imcode --connect: relays stdin and stdout to that
// socket, so `ssh host imcode --connect` is a remote core. unix sockets: afunix on Windows (no --connect relay there)
namespace CoreServer {
    int run(const std::filesystem::path& dir);
    int connect(const std::filesystem::path& dir);
    int stop(const std::filesystem::path& dir); // asks the core to save and exit, and waits for it
    // a connected socket (a descriptor, or a SOCKET on Windows) to the core of this folder, or -1; with `start`, a core is started first when none answers
    std::intptr_t attach(const std::filesystem::path& dir, bool start);
    // what a host process (the macOS Dock tile of the core) shows and asks
    int clients();                                      // windows and scripts attached right now
    int working();                                      // threads running a turn
    void requestStop();                                 // as a signal: save and exit
    bool launchWindow(const std::filesystem::path& dir); // this program as a window, detached
} // namespace CoreServer

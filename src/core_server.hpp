#pragma once

#include <filesystem>

// imcode --core: a process with no window that runs the threads of a data folder and serves
// them on a local socket (docs/core.md). imcode --connect: relays stdin and stdout to that
// socket, so `ssh host imcode --connect` is a remote core. unix only: elsewhere both say so
namespace CoreServer {
    int run(const std::filesystem::path& dir);
    int connect(const std::filesystem::path& dir);
} // namespace CoreServer

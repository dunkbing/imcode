#pragma once

#include <filesystem>

// imcode --core on macOS: the core with a Dock tile. while no window is attached the tile shows
// ("Running in Background"), its menu opens the window or stops the core; with a window the
// core is out of the Dock. returns the exit code
namespace CoreDock {
    int run(const std::filesystem::path& dir);
}

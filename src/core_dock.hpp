#pragma once

#include <filesystem>

// imcode --core on macOS: the core with a Dock tile. while no window is attached the tile shows
// ("Running in Background"), its menu opens the window or stops the core; with a window the
// core is out of the Dock. returns the exit code
namespace CoreDock {
    int run(const std::filesystem::path& dir);
}

namespace CoreDock {
    // starts this app's bundle as a new instance through LaunchServices, so the core has the app's icon and
    // name in the Dock; false when this binary is not inside a .app (a build folder): the caller spawns it
    bool launchBundled(const std::filesystem::path& dir, bool asCore);
} // namespace CoreDock

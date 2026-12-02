#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

// imcode --core on macOS: the core as an accessory app (never in the Dock). while no window is attached a menu-bar
// item ("Running in Background") opens the window or stops the core; with a window attached the item is hidden
// (the app has its own tray then). icon: png bytes of a template image, may be null. returns the exit code
namespace CoreDock {
    int run(const std::filesystem::path& dir, const uint8_t* icon = nullptr, size_t iconSize = 0);
}

namespace CoreDock {
    // starts this app's bundle as a new instance through LaunchServices, so the core has the app's icon and
    // name in the Dock; false when this binary is not inside a .app (a build folder): the caller spawns it
    bool launchBundled(const std::filesystem::path& dir, bool asCore);
} // namespace CoreDock

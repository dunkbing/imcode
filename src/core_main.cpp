// imcode-core: the core without a window, for a machine that has none (docs/core.md)
#include "core_server.hpp"
#include "core_sock.hpp"
#ifdef _WIN32
#include "core_dock.hpp"
#endif
#include <cstdio>
#include <cstdlib>
#include <string_view>

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "--version") {
        std::printf("imcode-core 1\n"); // the wire generation, which a window checks before it trusts this binary
        return 0;
    }
    std::filesystem::path dir;
    if (const char* set = std::getenv("IMCODE_DATA_DIR")) {
        dir = set;
#ifdef _WIN32
    } else if (const wchar_t* appData = _wgetenv(L"APPDATA")) { // where imshell::DataDir puts it
        dir = std::filesystem::path(appData) / "imcode";
#else
    } else if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
        dir = std::filesystem::path(xdg) / "imcode";
    } else if (const char* home = std::getenv("HOME")) {
        dir = std::filesystem::path(home) / ".local" / "share" / "imcode";
#endif
    } else {
        std::fprintf(stderr, "imcode-core: no data folder (set IMCODE_DATA_DIR)\n");
        return 2;
    }
    if (mode == "--core") {
#ifdef _WIN32
        return CoreDock::run(dir); // the notification-area item, and the server on a thread
#else
        return CoreServer::run(dir);
#endif
    }
    if (mode == "--serve") { // no tray: the server in this process, for a script or a service
        return CoreServer::run(dir);
    }
    if (mode == "--start") { // a core for this folder when none runs: detached in its own session (macos has no setsid command), then done
        const auto fd = CoreServer::attach(dir, true);
        if (fd < 0) {
            std::fprintf(stderr, "imcode-core: could not start a core for %s\n", dir.string().c_str());
            return 1;
        }
        sock::closeHandle(fd);
        return 0;
    }
    if (mode == "--connect") {
        return CoreServer::connect(dir);
    }
    if (mode == "--stop") {
        return CoreServer::stop(dir);
    }
    std::fprintf(stderr, "usage: imcode-core --core | --serve | --start | --connect | --stop | --version\n");
    return 2;
}

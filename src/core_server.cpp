#include "core_server.hpp"
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && !TARGET_OS_IPHONE
#include "core_dock.hpp"
#endif
#include <format>
#include <cstdio>

#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_IPHONE)
namespace CoreServer {
    int run(const std::filesystem::path&) {
        std::fprintf(stderr, "imcode: the core runs on macOS and Linux only\n");
        return 2;
    }
    int clients() { return 0; }
    int working() { return 0; }
    void requestStop() {}
    bool launchWindow(const std::filesystem::path&) { return false; }
    int attach(const std::filesystem::path&, bool) {
        return -1;
    }
    int stop(const std::filesystem::path&) {
        return 2;
    }
    int connect(const std::filesystem::path&) {
        return run({});
    }
} // namespace CoreServer
#else

#include "acp_host/registry.hpp"
#include "core.hpp"
#include "history.hpp"
#include "trace.hpp"
#include <cerrno>
#include <chrono>
#include <atomic>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <random>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>
#include <spawn.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
extern char** environ;
#include <vector>

namespace CoreServer {
    namespace {
        volatile std::sig_atomic_t stopRequested = 0;
        std::atomic<int> attachedClients{0}, workingThreads{0};

        // the socket beside the lock; past the length a socket path may have, a short one in a folder only this user enters
        std::string socketPath(const std::filesystem::path& dir) {
            std::string path = (dir / "core.sock").string();
            if (path.size() < sizeof(sockaddr_un::sun_path) - 1) {
                return path;
            }
            const std::string base = "/tmp/imcode-" + std::to_string(getuid());
            mkdir(base.c_str(), 0700);
            return base + "/" + std::to_string(std::hash<std::string>{}(dir.string())) + ".sock";
        }

        int dial(const std::string& path) {
            const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
            if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                if (fd >= 0) {
                    close(fd);
                }
                return -1;
            }
            return fd;
        }

        void setNonBlocking(int fd) {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        }

        struct Conn {
            int fd;
            Core::ClientId id;
            std::string in, out;
        };

        // true: the connection is still good
        bool flush(Conn& c) {
            while (!c.out.empty()) {
                const ssize_t n = write(c.fd, c.out.data(), c.out.size());
                if (n > 0) {
                    c.out.erase(0, static_cast<size_t>(n));
                } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
                    break;
                } else {
                    return false;
                }
            }
            return true;
        }

        std::string newInstance() {
            std::random_device rd;
            char buf[17];
            std::snprintf(buf, sizeof buf, "%08x%08x", rd(), rd());
            return buf;
        }
    } // namespace

    namespace {
        std::string selfPath() {
#ifdef __APPLE__
            char buf[4096];
            uint32_t size = sizeof buf;
            return _NSGetExecutablePath(buf, &size) == 0 ? std::string(buf) : std::string();
#else
            std::error_code ec;
            return std::filesystem::read_symlink("/proc/self/exe", ec).string();
#endif
        }

        // this program as a core, detached: its own session, no terminal, its log in the data folder
        bool spawnSelf(const std::filesystem::path& dir, bool asCore) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
            if (CoreDock::launchBundled(dir, asCore)) { // inside the .app: LaunchServices gives the core the app's icon and name
                return true;
            }
#endif
            const std::string exe = selfPath();
            if (exe.empty()) {
                return false;
            }
            std::vector<std::string> env;
            for (char** e = environ; *e; ++e) {
                if (std::strncmp(*e, "IMCODE_DATA_DIR=", 16) != 0) {
                    env.emplace_back(*e);
                }
            }
            env.push_back("IMCODE_DATA_DIR=" + dir.string());
            std::vector<char*> envp;
            for (auto& s : env) {
                envp.push_back(s.data());
            }
            envp.push_back(nullptr);
            const std::string log = (dir / "core.log").string();
            posix_spawn_file_actions_t files;
            posix_spawn_file_actions_init(&files);
            posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_addopen(&files, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
            posix_spawn_file_actions_adddup2(&files, 1, 2);
            posix_spawnattr_t attr;
            posix_spawnattr_init(&attr);
            posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
            char* argv[] = {const_cast<char*>(exe.c_str()), asCore ? const_cast<char*>("--core") : nullptr, nullptr};
            pid_t pid = 0;
            const int rc = posix_spawn(&pid, exe.c_str(), &files, &attr, argv, envp.data());
            posix_spawn_file_actions_destroy(&files);
            posix_spawnattr_destroy(&attr);
            return rc == 0;
        }
    } // namespace

    int clients() { return attachedClients; }
    int working() { return workingThreads; }
    void requestStop() { stopRequested = 1; }
    bool launchWindow(const std::filesystem::path& dir) { return spawnSelf(dir, false); }

    int attach(const std::filesystem::path& dir, bool start) {
        const std::string sock = socketPath(dir);
        int fd = dial(sock);
        if (fd >= 0 || !start) {
            return fd;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // a second core exits quietly on the lock, so a start that races another is harmless
        if (!spawnSelf(dir, true)) {
            return -1;
        }
        for (int i = 0; i < 100 && fd < 0; ++i) { // up to 5 s: the core loads its state before it listens
            usleep(50 * 1000);
            fd = dial(sock);
        }
        return fd;
    }

    int run(const std::filesystem::path& dir) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // one core per data folder: the lock lives as long as the process, the OS drops it on a crash
        const int lockFd = open((dir / "core.lock").c_str(), O_RDWR | O_CREAT, 0600);
        if (lockFd < 0 || flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
            std::fprintf(stderr, "imcode: a core already runs for %s\n", dir.c_str());
            return 0; // quietly: stopping a core never makes something start another
        }
        const std::string sock = socketPath(dir);
        if (const int live = dial(sock); live >= 0) { // answers although the lock was free: not ours to replace
            close(live);
            std::fprintf(stderr, "imcode: something already listens at %s\n", sock.c_str());
            return 1;
        }

        AcpRegistry::setInstallRoot(dir / "agents");
        History::setCacheDir(dir / "remote-cache");
        trace::open(dir);
        trace::event("core.start", std::format("data={}", dir.string()));
        const auto file = dir;
        Store::Data data = Store::load(file);
        Core core(data, newInstance());

        // bound last, so no client sees a core that is still loading
        unlink(sock.c_str());
        const int listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
        if (listenFd < 0 || bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(listenFd, 16) != 0) {
            std::fprintf(stderr, "imcode: cannot listen at %s: %s\n", sock.c_str(), std::strerror(errno));
            return 1;
        }
        chmod(sock.c_str(), 0600);
        setNonBlocking(listenFd);
        if (ftruncate(lockFd, 0) == 0) { // where it listens, for a client with another environment
            const ssize_t written = write(lockFd, sock.data(), sock.size());
            (void)written;
        }
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, [](int) { stopRequested = 1; });
        signal(SIGINT, [](int) { stopRequested = 1; });
        std::fprintf(stderr, "imcode: core listening at %s\n", sock.c_str());

        std::vector<Conn> conns;
        auto dropClient = [&](size_t i) {
            core.disconnect(conns[i].id);
            close(conns[i].fd);
            conns.erase(conns.begin() + static_cast<std::ptrdiff_t>(i));
        };
        auto save = [&] {
            Store::saveState(file, data); // settings are the windows', not the core's
            trace::event("core.save", std::format("threads={}", data.threads.size()));
        };
        bool dirty = false;
        auto lastSave = std::chrono::steady_clock::now();
        constexpr size_t kOutLimit = 8u << 20; // a client this far behind is dropped; it resumes
        while (!stopRequested && !core.stopRequested()) {
            std::vector<pollfd> fds{{listenFd, POLLIN, 0}};
            for (const auto& c : conns) {
                fds.push_back({c.fd, static_cast<short>(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0});
            }
            // shortcut: a tick of 100 ms while idle; the agents' own wake-up could end the wait early
            poll(fds.data(), fds.size(), core.anyBusy() ? 20 : 100);
            attachedClients = static_cast<int>(conns.size());
            workingThreads = core.busyCount();
            if (fds[0].revents & POLLIN) {
                while (const int fd = accept(listenFd, nullptr, nullptr)) {
                    if (fd < 0) {
                        break;
                    }
                    setNonBlocking(fd);
                    conns.push_back({fd, core.connect(), {}, {}});
                }
            }
            for (size_t i = conns.size(); i-- > 0;) {
                if (i + 1 >= fds.size() || !(fds[i + 1].revents & (POLLIN | POLLHUP | POLLERR))) {
                    continue;
                }
                char buf[65536];
                const ssize_t n = read(conns[i].fd, buf, sizeof buf);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    dropClient(i);
                    continue;
                }
                if (n > 0) {
                    conns[i].in.append(buf, static_cast<size_t>(n));
                }
                for (size_t nl; (nl = conns[i].in.find('\n')) != std::string::npos;) {
                    const std::string line = conns[i].in.substr(0, nl);
                    conns[i].in.erase(0, nl + 1);
                    if (const std::string reply = core.handle(conns[i].id, line); !reply.empty()) {
                        conns[i].out += reply + "\n";
                    }
                }
            }
            core.poll();
            for (size_t i = conns.size(); i-- > 0;) {
                for (const auto& line : core.drain(conns[i].id)) {
                    conns[i].out += line + "\n";
                }
                if (conns[i].out.size() > kOutLimit || !flush(conns[i])) {
                    dropClient(i);
                }
            }
            dirty = core.takeChanged() || dirty;
            if (dirty && std::chrono::steady_clock::now() - lastSave > std::chrono::seconds(1)) {
                save();
                dirty = false;
                lastSave = std::chrono::steady_clock::now();
            }
        }
        save();
        for (auto& c : conns) {
            close(c.fd);
        }
        unlink(sock.c_str());
        trace::event("core.stop", "");
        return 0;
    }


    int stop(const std::filesystem::path& dir) {
        const std::string sock = socketPath(dir);
        const int fd = dial(sock);
        if (fd < 0) {
            std::fprintf(stderr, "imcode: no core is running for %s\n", dir.c_str());
            return 0; // already stopped is stopped
        }
        const std::string request = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server.stop\",\"params\":{}}\n";
        if (write(fd, request.data(), request.size()) < 0) {
            close(fd);
            return 1;
        }
        char buf[256];
        while (read(fd, buf, sizeof buf) > 0) { // until it closes: it saved and left
        }
        close(fd);
        return 0;
    }

    int connect(const std::filesystem::path& dir) {
        std::string sock = socketPath(dir);
        if (std::ifstream in(dir / "core.lock"); in) { // the core wrote where it listens
            std::string where;
            std::getline(in, where);
            if (!where.empty()) {
                sock = where;
            }
        }
        const int fd = dial(sock);
        if (fd < 0) {
            std::fprintf(stderr, "imcode: no core is running for %s (start one with imcode --core)\n", dir.c_str());
            return 1;
        }
        signal(SIGPIPE, SIG_IGN);
        char buf[65536];
        bool stdinOpen = true;
        for (;;) {
            pollfd fds[2] = {{fd, POLLIN, 0}, {0, static_cast<short>(stdinOpen ? POLLIN : 0), 0}};
            if (poll(fds, 2, -1) < 0 && errno != EINTR) {
                return 1;
            }
            if (fds[0].revents & (POLLIN | POLLHUP)) {
                const ssize_t n = read(fd, buf, sizeof buf);
                if (n <= 0) {
                    return 0; // the core went away
                }
                if (write(1, buf, static_cast<size_t>(n)) < 0) {
                    return 0;
                }
            }
            if (stdinOpen && (fds[1].revents & (POLLIN | POLLHUP))) {
                const ssize_t n = read(0, buf, sizeof buf);
                if (n <= 0) {
                    stdinOpen = false;
                    shutdown(fd, SHUT_WR); // no more requests; the answers still come
                } else if (write(fd, buf, static_cast<size_t>(n)) < 0) {
                    return 0;
                }
            }
        }
    }
} // namespace CoreServer

#endif

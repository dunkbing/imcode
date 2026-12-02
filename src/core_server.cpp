#include "core_server.hpp"
#include "core_sock.hpp" // before windows.h
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && !TARGET_OS_IPHONE && !defined(IMCODE_STANDALONE_CORE)
#include "core_dock.hpp"
#endif
#include <format>
#include <cstdio>

#if defined(__APPLE__) && TARGET_OS_IPHONE
namespace CoreServer {
    int run(const std::filesystem::path&) {
        std::fprintf(stderr, "imcode: the core runs on desktop systems only\n");
        return 2;
    }
    int clients() { return 0; }
    int working() { return 0; }
    void requestStop() {}
    bool launchWindow(const std::filesystem::path&) { return false; }
    std::intptr_t attach(const std::filesystem::path&, bool) {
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
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

namespace CoreServer {
    namespace {
        volatile std::sig_atomic_t stopRequested = 0;
        std::atomic<int> attachedClients{0}, workingThreads{0};

        // the socket beside the lock; past the length a socket path may have, a short one in a folder only this user enters
        std::string socketPath(const std::filesystem::path& dir) {
            std::string path = (dir / "core.sock").string();
            if (path.size() < sock::kPathMax - 1) {
                return path;
            }
#ifdef _WIN32
            return (std::filesystem::temp_directory_path() / ("imcode-" + std::to_string(std::hash<std::string>{}(dir.string())) + ".sock")).string();
#else
            const std::string base = "/tmp/imcode-" + std::to_string(getuid());
            mkdir(base.c_str(), 0700);
            return base + "/" + std::to_string(std::hash<std::string>{}(dir.string())) + ".sock";
#endif
        }

        struct Conn {
            sock::Handle fd;
            Core::ClientId id;
            std::string in, out;
        };

        // true: the connection is still good
        bool flush(Conn& c) {
            while (!c.out.empty()) {
                const long n = sock::sendSome(c.fd, c.out.data(), c.out.size());
                if (n > 0) {
                    c.out.erase(0, static_cast<size_t>(n));
                } else if (n < 0 && sock::wouldBlock()) {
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

        // one core per data folder: held as long as the process lives, the OS drops it on a crash. the file also
        // holds where the core listens, so it stays readable by others while locked
        class FolderLock {
        public:
            FolderLock() = default;
            FolderLock(const FolderLock&) = delete;
            FolderLock& operator=(const FolderLock&) = delete;
            ~FolderLock() { // the lock goes with the file: a later core in this process can take it
#ifdef _WIN32
                if (handle_ != INVALID_HANDLE_VALUE) {
                    CloseHandle(handle_);
                }
#else
                if (fd_ >= 0) {
                    ::close(fd_);
                }
#endif
            }
            bool acquire(const std::filesystem::path& file) {
#ifdef _WIN32
                handle_ = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (handle_ == INVALID_HANDLE_VALUE) {
                    return false;
                }
                OVERLAPPED at{}; // one byte far past the text: a locked range cannot be read by anyone else
                at.Offset = 0x7FFFFFF0;
                return LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at) != 0;
#else
                fd_ = open(file.c_str(), O_RDWR | O_CREAT, 0600);
                return fd_ >= 0 && flock(fd_, LOCK_EX | LOCK_NB) == 0;
#endif
            }
            void write(const std::string& text) {
#ifdef _WIN32
                SetFilePointer(handle_, 0, nullptr, FILE_BEGIN);
                SetEndOfFile(handle_);
                DWORD done = 0;
                WriteFile(handle_, text.data(), static_cast<DWORD>(text.size()), &done, nullptr);
#else
                if (ftruncate(fd_, 0) == 0) {
                    const ssize_t written = ::write(fd_, text.data(), text.size());
                    (void)written;
                }
#endif
            }

        private:
#ifdef _WIN32
            HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
            int fd_ = -1;
#endif
        };

        std::string selfPath() {
#if defined(_WIN32)
            wchar_t buf[32768];
            const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
            if (!n) {
                return std::string();
            }
            const std::u8string u8 = std::filesystem::path(std::wstring(buf, n)).u8string();
            return std::string(u8.begin(), u8.end());
#elif defined(__APPLE__)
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
#if defined(__APPLE__) && !TARGET_OS_IPHONE && !defined(IMCODE_STANDALONE_CORE)
            if (CoreDock::launchBundled(dir, asCore)) { // inside the .app: LaunchServices gives the core the app's icon and name
                return true;
            }
#endif
            const std::string exe = selfPath();
            if (exe.empty()) {
                return false;
            }
#ifdef _WIN32
            // no console, its own process group, outside the job of whoever started it (a shell or a service
            // that ends takes its job's processes with it), stdout and stderr to the log: the only handle it inherits
            SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
            const HANDLE log = CreateFileW((dir / "core.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            const HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
            if (log == INVALID_HANDLE_VALUE || nul == INVALID_HANDLE_VALUE) {
                return false;
            }
            SetEnvironmentVariableW(L"IMCODE_DATA_DIR", dir.c_str()); // the child copies this process's environment
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof startup;
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = nul;
            startup.StartupInfo.hStdOutput = log;
            startup.StartupInfo.hStdError = log;
            HANDLE only[] = {nul, log};
            SIZE_T listSize = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
            std::vector<char> list(listSize);
            startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
            InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &listSize);
            UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, only, sizeof only, nullptr, nullptr);
            std::wstring command = L"\"" + std::filesystem::path(reinterpret_cast<const char8_t*>(exe.c_str())).wstring() + L"\"" + (asCore ? L" --core" : L"");
            PROCESS_INFORMATION child{};
            const DWORD base = EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
            BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, base | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &startup.StartupInfo, &child);
            if (!ok && GetLastError() == ERROR_ACCESS_DENIED) { // the job does not allow leaving it: inside it, then
                ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, base, nullptr, nullptr, &startup.StartupInfo, &child);
            }
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            CloseHandle(log);
            CloseHandle(nul);
            if (ok) {
                CloseHandle(child.hThread);
                CloseHandle(child.hProcess);
            }
            return ok != 0;
#else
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
#endif
        }
    } // namespace

    int clients() { return attachedClients; }
    int working() { return workingThreads; }
    void requestStop() { stopRequested = 1; }
    bool launchWindow(const std::filesystem::path& dir) { return spawnSelf(dir, false); }

    std::intptr_t attach(const std::filesystem::path& dir, bool start) {
        const std::string path = socketPath(dir);
        sock::Handle fd = sock::dial(path);
        if (fd != sock::kBad || !start) {
            return fd;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // a second core exits quietly on the lock, so a start that races another is harmless
        if (!spawnSelf(dir, true)) {
            return sock::kBad;
        }
        for (int i = 0; i < 100 && fd == sock::kBad; ++i) { // up to 5 s: the core loads its state before it listens
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            fd = sock::dial(path);
        }
        return fd;
    }

    int run(const std::filesystem::path& dir) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        FolderLock lock;
        if (!lock.acquire(dir / "core.lock")) {
            std::fprintf(stderr, "imcode: a core already runs for %s\n", dir.string().c_str());
            return 0; // quietly: stopping a core never makes something start another
        }
        const std::string path = socketPath(dir);
        if (const sock::Handle live = sock::dial(path); live != sock::kBad) { // answers although the lock was free: not ours to replace
            sock::closeHandle(live);
            std::fprintf(stderr, "imcode: something already listens at %s\n", path.c_str());
            return 1;
        }

        // IMCODE_AGENTS_DIR: another app's agents folder (dearsql keeps its own downloads in ~/.dearsql/agents)
        const char* agents = std::getenv("IMCODE_AGENTS_DIR");
        AcpRegistry::setInstallRoot(agents && *agents ? std::filesystem::path(agents) : dir / "agents");
        History::setCacheDir(dir / "remote-cache");
        trace::open(dir);
        trace::event("core.start", std::format("data={}", dir.string()));
        const auto file = dir;
        Store::Data data = Store::load(file);
        Core core(data, newInstance());
        core.setExe(selfPath());

        // bound last, so no client sees a core that is still loading
        std::filesystem::remove(path, ec);
        const sock::Handle listenFd = sock::listenAt(path);
        if (listenFd == sock::kBad) {
            std::fprintf(stderr, "imcode: cannot listen at %s: %s\n", path.c_str(), std::strerror(errno));
            return 1;
        }
#ifndef _WIN32
        chmod(path.c_str(), 0600);
        signal(SIGPIPE, SIG_IGN);
#endif
        lock.write(path); // where it listens, for a client with another environment
        signal(SIGTERM, [](int) { stopRequested = 1; });
        signal(SIGINT, [](int) { stopRequested = 1; });
        std::fprintf(stderr, "imcode: core listening at %s\n", path.c_str());

        std::vector<Conn> conns;
        auto dropClient = [&](size_t i) {
            core.disconnect(conns[i].id);
            sock::closeHandle(conns[i].fd);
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
            std::vector<sock::Wait> waits{{listenFd, false, false}};
            for (const auto& c : conns) {
                waits.push_back({c.fd, !c.out.empty(), false});
            }
            // shortcut: a tick of 100 ms while idle; the agents' own wake-up could end the wait early
            sock::waitFor(waits, core.anyBusy() ? 20 : 100);
            attachedClients = static_cast<int>(conns.size());
            workingThreads = core.busyCount();
            if (waits[0].readable) {
                while (const sock::Handle fd = sock::acceptOne(listenFd)) {
                    if (fd == sock::kBad) {
                        break;
                    }
                    sock::setNonBlocking(fd);
                    conns.push_back({fd, core.connect(), {}, {}});
                }
            }
            for (size_t i = conns.size(); i-- > 0;) {
                if (i + 1 >= waits.size() || !waits[i + 1].readable) {
                    continue;
                }
                char buf[65536];
                const long n = sock::recvSome(conns[i].fd, buf, sizeof buf);
                if (n == 0 || (n < 0 && !sock::wouldBlock())) {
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
            sock::closeHandle(c.fd);
        }
        sock::closeHandle(listenFd);
        std::filesystem::remove(path, ec);
        trace::event("core.stop", "");
        return 0;
    }


    int stop(const std::filesystem::path& dir) {
        const std::string path = socketPath(dir);
        const sock::Handle fd = sock::dial(path);
        if (fd == sock::kBad) {
            std::fprintf(stderr, "imcode: no core is running for %s\n", dir.string().c_str());
            return 0; // already stopped is stopped
        }
        const std::string request = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server.stop\",\"params\":{}}\n";
        if (sock::sendSome(fd, request.data(), request.size()) < 0) {
            sock::closeHandle(fd);
            return 1;
        }
        char buf[256];
        while (sock::recvSome(fd, buf, sizeof buf) > 0) { // until it closes: it saved and left
        }
        sock::closeHandle(fd);
        return 0;
    }

#ifdef _WIN32
    int connect(const std::filesystem::path&) { // shortcut: the stdin and stdout relay is for a remote host, and Windows is not one yet
        std::fprintf(stderr, "imcode: --connect is not available on Windows\n");
        return 2;
    }
#else
    int connect(const std::filesystem::path& dir) {
        std::string path = socketPath(dir);
        if (std::ifstream in(dir / "core.lock"); in) { // the core wrote where it listens
            std::string where;
            std::getline(in, where);
            if (!where.empty()) {
                path = where;
            }
        }
        const sock::Handle fd = sock::dial(path);
        if (fd == sock::kBad) {
            std::fprintf(stderr, "imcode: no core is running for %s (start one with imcode --core)\n", dir.c_str());
            return 1;
        }
        signal(SIGPIPE, SIG_IGN);
        char buf[65536];
        bool stdinOpen = true;
        for (;;) {
            pollfd fds[2] = {{static_cast<int>(fd), POLLIN, 0}, {0, static_cast<short>(stdinOpen ? POLLIN : 0), 0}};
            if (poll(fds, 2, -1) < 0 && errno != EINTR) {
                return 1;
            }
            if (fds[0].revents & (POLLIN | POLLHUP)) {
                const long n = sock::recvSome(fd, buf, sizeof buf);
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
                    sock::shutdownWrite(fd); // no more requests; the answers still come
                } else if (sock::sendSome(fd, buf, static_cast<size_t>(n)) < 0) {
                    return 0;
                }
            }
        }
    }
#endif
} // namespace CoreServer

#endif

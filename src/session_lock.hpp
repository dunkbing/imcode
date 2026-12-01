#pragma once

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

// one live agent per session id on this machine, whichever core or window runs it: two agents resuming the same Claude
// session would both append to its transcript. the lock is a file under ~/.imcode/session-locks held while the agent
// lives (the os drops it with the process); the file says who holds it
class SessionLock {
public:
    // null when another process holds it; `owner` then says which (its pid)
    static std::unique_ptr<SessionLock> take(const std::string& session, std::string& owner) {
#ifdef _WIN32
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        if (!home || session.empty() || session.find('/') != std::string::npos || session.find('\\') != std::string::npos) {
            return std::unique_ptr<SessionLock>(new SessionLock()); // nothing to lock on: not blocked
        }
        const auto dir = std::filesystem::path(home) / ".imcode" / "session-locks";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const auto file = dir / (session + ".lock");
#ifdef _WIN32
        // the lock is one byte far past the text, so the owner's pid stays readable while it is held
        const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return std::unique_ptr<SessionLock>(new SessionLock()); // cannot lock: not blocked
        }
        OVERLAPPED at{};
        at.Offset = 0x7FFFFFF0;
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at)) {
            char buf[32] = {};
            DWORD n = 0;
            owner = ReadFile(h, buf, sizeof buf - 1, &n, nullptr) && n > 0 ? std::string(buf, n) : std::string("another process");
            CloseHandle(h);
            return nullptr;
        }
        const std::string me = std::to_string(GetCurrentProcessId());
        DWORD written = 0;
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
        WriteFile(h, me.data(), static_cast<DWORD>(me.size()), &written, nullptr);
        return std::unique_ptr<SessionLock>(new SessionLock(h));
#else
        const int fd = open(file.c_str(), O_RDWR | O_CREAT, 0600);
        if (fd < 0) {
            return std::unique_ptr<SessionLock>(new SessionLock()); // cannot lock: not blocked
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            char buf[32] = {};
            const ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
            owner = n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string("another process");
            close(fd);
            return nullptr;
        }
        const std::string me = std::to_string(getpid());
        if (ftruncate(fd, 0) == 0) {
            const ssize_t written = pwrite(fd, me.data(), me.size(), 0);
            (void)written;
        }
        return std::unique_ptr<SessionLock>(new SessionLock(fd));
#endif
    }
    ~SessionLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
#else
        if (fd_ >= 0) {
            close(fd_);
        }
#endif
    }
    SessionLock(const SessionLock&) = delete;
    SessionLock& operator=(const SessionLock&) = delete;

private:
#ifdef _WIN32
    SessionLock() = default;
    explicit SessionLock(HANDLE h) : handle_(h) {}
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    SessionLock() = default;
    explicit SessionLock(int fd) : fd_(fd) {}
    int fd_ = -1;
#endif
};

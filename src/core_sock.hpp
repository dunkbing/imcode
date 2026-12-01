#pragma once

// the few calls the core and its link make on a local socket, the same on every platform:
// unix sockets, which windows 10 and newer have too (afunix)
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef FD_SETSIZE
#define FD_SETSIZE 1024
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace sock {
    using Handle = std::intptr_t; // a descriptor, or a SOCKET (pointer sized)
    constexpr Handle kBad = -1;
    constexpr std::size_t kPathMax = sizeof(sockaddr_un::sun_path);

    inline void init() {
#ifdef _WIN32
        static const bool started = [] {
            WSADATA data;
            return WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }();
        (void)started;
#endif
    }

    inline bool wouldBlock() {
#ifdef _WIN32
        const int e = WSAGetLastError();
        return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
    }

    inline void closeHandle(Handle h) {
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(h));
#else
        ::close(static_cast<int>(h));
#endif
    }

    inline void setNonBlocking(Handle h) {
#ifdef _WIN32
        u_long on = 1;
        ioctlsocket(static_cast<SOCKET>(h), FIONBIO, &on);
#else
        const int fd = static_cast<int>(h);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
    }

    inline void shutdownWrite(Handle h) {
#ifdef _WIN32
        shutdown(static_cast<SOCKET>(h), SD_SEND);
#else
        shutdown(static_cast<int>(h), SHUT_WR);
#endif
    }

    inline void shutdownBoth(Handle h) { // ends a read in progress on another thread
#ifdef _WIN32
        shutdown(static_cast<SOCKET>(h), SD_BOTH);
#else
        shutdown(static_cast<int>(h), SHUT_RDWR);
#endif
    }

    // bytes read, 0 when the peer closed, -1 on an error (wouldBlock() tells a retry from a failure)
    inline long recvSome(Handle h, char* buf, std::size_t size) {
#ifdef _WIN32
        return recv(static_cast<SOCKET>(h), buf, static_cast<int>(size), 0);
#else
        return static_cast<long>(::read(static_cast<int>(h), buf, size));
#endif
    }

    inline long sendSome(Handle h, const char* buf, std::size_t size) {
#ifdef _WIN32
        return send(static_cast<SOCKET>(h), buf, static_cast<int>(size), 0);
#else
        return static_cast<long>(::write(static_cast<int>(h), buf, size));
#endif
    }

    inline Handle dial(const std::string& path) {
        init();
#ifdef _WIN32
        const SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            return kBad;
        }
#else
        const int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) {
            return kBad;
        }
#endif
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closeHandle(static_cast<Handle>(s));
            return kBad;
        }
        return static_cast<Handle>(s);
    }

    // bound at path (a stale file there is replaced), listening, not blocking; kBad when it cannot
    inline Handle listenAt(const std::string& path) {
        init();
#ifdef _WIN32
        const SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            return kBad;
        }
#else
        const int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) {
            return kBad;
        }
#endif
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) {
            closeHandle(static_cast<Handle>(s));
            return kBad;
        }
        setNonBlocking(static_cast<Handle>(s));
        return static_cast<Handle>(s);
    }

    inline Handle acceptOne(Handle listener) { // kBad when none is waiting
#ifdef _WIN32
        const SOCKET s = accept(static_cast<SOCKET>(listener), nullptr, nullptr);
        return s == INVALID_SOCKET ? kBad : static_cast<Handle>(s);
#else
        const int s = accept(static_cast<int>(listener), nullptr, nullptr);
        return s < 0 ? kBad : static_cast<Handle>(s);
#endif
    }

    struct Wait {
        Handle handle;
        bool wantWrite = false;
        bool readable = false; // set by waitFor: worth a read (data, a hang-up or an error)
    };

    // blocks up to ms for any handle to be readable (or, with wantWrite, to have room); sets readable
    inline void waitFor(std::vector<Wait>& waits, int ms) {
#ifdef _WIN32
        fd_set reads, writes;
        FD_ZERO(&reads);
        FD_ZERO(&writes);
        for (const auto& w : waits) {
            FD_SET(static_cast<SOCKET>(w.handle), &reads);
            if (w.wantWrite) {
                FD_SET(static_cast<SOCKET>(w.handle), &writes);
            }
        }
        timeval tv{ms / 1000, (ms % 1000) * 1000};
        const int n = select(0, &reads, &writes, nullptr, &tv);
        for (auto& w : waits) {
            w.readable = n > 0 && FD_ISSET(static_cast<SOCKET>(w.handle), &reads);
        }
#else
        std::vector<pollfd> fds;
        for (const auto& w : waits) {
            fds.push_back({static_cast<int>(w.handle), static_cast<short>(POLLIN | (w.wantWrite ? POLLOUT : 0)), 0});
        }
        poll(fds.data(), fds.size(), ms);
        for (std::size_t i = 0; i < waits.size(); ++i) {
            waits[i].readable = (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0;
        }
#endif
    }
} // namespace sock

#include "trace.hpp"
#include "ssh.hpp"
#include "home.hpp"

#include "keychain.hpp"
#include "acp_host/process_runner.hpp"
#include "ssh_config.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <map>
#include <mutex>
#include <future>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
    // the few socket calls that differ between winsock and posix
#ifdef _WIN32
    using Socket = SOCKET;
    int pollSocket(Socket s, short events, int ms) {
        WSAPOLLFD p{s, events, 0};
        return WSAPoll(&p, 1, ms);
    }
    void closeSocket(Socket s) {
        closesocket(s);
    }
    void setNonBlocking(Socket s, bool on) {
        u_long value = on ? 1 : 0;
        ioctlsocket(s, FIONBIO, &value);
    }
    bool connecting() {
        return WSAGetLastError() == WSAEWOULDBLOCK;
    }
    std::string resolveError(int rc) {
        return gai_strerrorA(rc); // the narrow one: UNICODE may be defined
    }
    // once per process, before the first socket
    const bool winsockReady = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
#else
    using Socket = int;
    int pollSocket(Socket s, short events, int ms) {
        pollfd p{.fd = s, .events = events, .revents = 0};
        return poll(&p, 1, ms);
    }
    void closeSocket(Socket s) {
        ::close(s);
    }
    void setNonBlocking(Socket s, bool on) {
        const int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
    }
    bool connecting() {
        return errno == EINPROGRESS;
    }
    std::string resolveError(int rc) {
        return gai_strerror(rc);
    }
#endif
    constexpr Socket kNoSocket = static_cast<Socket>(LIBSSH2_INVALID_SOCKET);
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
} // namespace

namespace Ssh {

    // a local port that reaches a port on the host: its accept loop and the connections it pumps
    struct Forward {
        Socket listen = kNoSocket;
        int port = 0, remotePort = 0;
        std::atomic<bool> stop{false};
        std::atomic<int> active{0};
        std::thread acceptor;
        ~Forward();
    };

    struct Session::Impl {
        Socket sock = kNoSocket;
        LIBSSH2_SESSION* session = nullptr;
        LIBSSH2_SFTP* sftp = nullptr;
        std::mutex mutex; // libssh2 allows one thread in a session at a time
        std::atomic<bool> dead{false};
        std::string host;
        std::atomic<long long> lastRxMs{0}; // when bytes last came in: a link that goes quiet for long is dead (keepalive replies come every few seconds)
        void die(const char* why) {
            if (!dead.exchange(true)) {
                trace::warn("ssh.dead", host + " " + why);
            }
        }
        std::string secret; // keyboard-interactive reads it through the session's abstract
        std::mutex forwardMutex;
        std::map<int, std::unique_ptr<Forward>> forwards;
    };

    namespace {
        constexpr const char* kKeyService = "imcode.ssh.key";
        constexpr const char* kKeyIndex = "imcode.ssh.keys"; // service of the entry that lists the names
        constexpr const char* kPubService = "imcode.ssh.pub"; // a generated key's public half
        constexpr const char* kPassService = "imcode.ssh.pass";       // a key's kept passphrase
        constexpr const char* kHostKeyService = "imcode.ssh.hostkey"; // the key chosen for a host
        std::atomic<bool> gRemember{true};
        std::string hostKey(const std::string& host) {
            return Keychain::read(kHostKeyService, host);
        }
        using Clock = std::chrono::steady_clock;

        std::string home() {
            const char* h = homeEnv();
            return h ? h : "";
        }

        std::string lastError(LIBSSH2_SESSION* session) {
            char* msg = nullptr;
            libssh2_session_last_error(session, &msg, nullptr, 0);
            return msg ? msg : "unknown error";
        }

        bool again(LIBSSH2_SESSION*, long rc) {
            return rc == LIBSSH2_ERROR_EAGAIN;
        }
        template <class T> bool again(LIBSSH2_SESSION* session, T* made) {
            return !made && libssh2_session_last_errno(session) == LIBSSH2_ERROR_EAGAIN;
        }

        long long nowMs() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        // nothing came in for this long although keepalives ask for an answer every 15 s: the link is gone, whatever tcp still believes
        bool silent(const Session::Impl& i) {
            const long long last = i.lastRxMs;
            return last > 0 && nowMs() - last > 45'000;
        }
#ifndef _WIN32
        // libssh2's own recv, noting when bytes arrive. the error comes back as -errno, as libssh2 expects
        ssize_t recvNoted(libssh2_socket_t sock, void* buf, size_t len, int flags, void** abstract) {
            const ssize_t n = ::recv(sock, buf, len, flags);
            if (n > 0) {
                static_cast<Session::Impl*>(*abstract)->lastRxMs = nowMs();
            }
            return n < 0 ? -errno : n;
        }
#endif

        void waitSocket(Socket sock) {
            // short: another thread may have read the packet this one waits for
            pollSocket(sock, POLLIN, 20);
        }

        // f under the session lock, again while libssh2 wants the socket. the session is
        // non-blocking so a reader waiting for output never holds the lock against a writer
        template <class F> auto retry(Session::Impl& i, F f, int timeoutMs = 15000) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
            for (;;) {
                {
                    std::lock_guard lock(i.mutex);
                    auto result = f();
                    if (!again(i.session, result) || Clock::now() > deadline) {
                        return result;
                    }
                }
                waitSocket(i.sock);
            }
        }

        // tcp connect with a timeout, trying every address of the host
        Socket connectTo(const std::string& host, int port, std::string& error) {
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* res = nullptr;
            if (const int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
                rc != 0) {
                error = "Could not resolve " + host + ": " + resolveError(rc);
                return kNoSocket;
            }
            Socket result = kNoSocket;
            for (addrinfo* a = res; a && result == kNoSocket; a = a->ai_next) {
                const Socket s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
                if (s == kNoSocket) {
                    continue;
                }
                setNonBlocking(s, true);
                int err = 0;
                socklen_t len = sizeof(err);
                if ((connect(s, a->ai_addr, a->ai_addrlen) == 0 || connecting()) &&
                    pollSocket(s, POLLOUT, 10000) == 1 &&
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) == 0 && err == 0) {
                    setNonBlocking(s, false);
#ifdef SO_NOSIGPIPE
                    int on = 1;
                    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
                    result = s;
                } else {
                    closeSocket(s);
                }
            }
            freeaddrinfo(res);
            if (result == kNoSocket) {
                error = "Could not reach " + host + ":" + std::to_string(port);
            }
            return result;
        }

        int knownHostKeyMask(int type) {
            switch (type) {
            case LIBSSH2_HOSTKEY_TYPE_RSA:
                return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
            case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
                return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
            case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
                return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
            case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
                return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
            case LIBSSH2_HOSTKEY_TYPE_ED25519:
                return LIBSSH2_KNOWNHOST_KEY_ED25519;
            default:
                return 0;
            }
        }

        // ssh's StrictHostKeyChecking=accept-new: a known key must match, a new host is
        // remembered. read line by line (readfile stops at a line it cannot parse)
        std::string checkHostKey(LIBSSH2_SESSION* session, const std::string& host, int port) {
            std::string path = home() + "/.ssh/known_hosts";
            if (const char* f = std::getenv("IMCODE_SSH_KNOWN_HOSTS_FILE"); f && *f) {
                path = f; // tests leave the real file alone
            }
            size_t keyLen = 0;
            int keyType = 0;
            const char* key = libssh2_session_hostkey(session, &keyLen, &keyType);
            const int mask = knownHostKeyMask(keyType);
            LIBSSH2_KNOWNHOSTS* known = libssh2_knownhost_init(session);
            if (!key || !mask || !known) {
                return "Could not check the host key of " + host;
            }
            std::ifstream in(path);
            for (std::string line; std::getline(in, line);) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (!line.empty() && line[0] != '#') {
                    libssh2_knownhost_readline(known, line.c_str(), line.size(),
                                               LIBSSH2_KNOWNHOST_FILE_OPENSSH);
                }
            }
            in.close();

            const int typeMask = LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | mask;
            const int check =
                libssh2_knownhost_checkp(known, host.c_str(), port, key, keyLen, typeMask, nullptr);
            std::string error;
            if (check == LIBSSH2_KNOWNHOST_CHECK_MISMATCH) {
                error = "The host key of " + host + " has changed. If the machine was reinstalled, " +
                        "remove its old line from " + path +
                        "; otherwise someone may be intercepting the connection.";
            } else if (check != LIBSSH2_KNOWNHOST_CHECK_MATCH) {
                const std::string name =
                    port == 22 ? host : "[" + host + "]:" + std::to_string(port);
                libssh2_knownhost* entry = nullptr;
                char line[4096];
                size_t lineLen = 0;
                if (libssh2_knownhost_addc(known, name.c_str(), nullptr, key, keyLen, nullptr, 0,
                                           typeMask, &entry) == 0 &&
                    libssh2_knownhost_writeline(known, entry, line, sizeof(line), &lineLen,
                                                LIBSSH2_KNOWNHOST_FILE_OPENSSH) == 0) {
                    std::error_code ec;
                    std::filesystem::create_directories(
                        std::filesystem::path(path).parent_path(), ec);
                    std::ofstream out(path, std::ios::app | std::ios::binary);
                    out.write(line, static_cast<std::streamsize>(lineLen));
                    if (lineLen == 0 || line[lineLen - 1] != '\n') {
                        out << '\n';
                    }
                }
            }
            libssh2_knownhost_free(known);
            return error;
        }

        // keyboard-interactive servers ask for the password as a prompt
        void answerWithSecret(const char*, int, const char*, int, int numPrompts,
                              const LIBSSH2_USERAUTH_KBDINT_PROMPT*,
                              LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses, void** abstract) {
            const std::string* secret = &static_cast<const Session::Impl*>(*abstract)->secret;
            for (int i = 0; i < numPrompts; ++i) {
                responses[i].text = strdup(secret->c_str());
                responses[i].length = static_cast<unsigned int>(secret->size());
            }
        }

        struct Target {
            std::string user, host, identityFile, typed; // typed: the name as the app holds it
            int port = 22;
        };

        Target resolve(const std::string& name) {
            Target t;
            t.typed = name;
            std::string rest = name;
            if (const auto at = rest.find('@'); at != std::string::npos) {
                t.user = rest.substr(0, at);
                rest = rest.substr(at + 1);
            }
            if (const auto colon = rest.rfind(':'); colon != std::string::npos) {
                t.port = std::atoi(rest.c_str() + colon + 1);
                rest = rest.substr(0, colon);
            }
            t.host = rest;
            const char* config = std::getenv("IMCODE_SSH_CONFIG"); // tests
            for (const auto& entry : parseSSHConfig(config ? config : "")) {
                if (entry.alias != rest) {
                    continue;
                }
                if (!entry.hostname.empty()) {
                    t.host = entry.hostname;
                }
                if (t.user.empty()) {
                    t.user = entry.user;
                }
                if (t.port == 22) {
                    t.port = entry.port;
                }
                t.identityFile = entry.identityFile;
                break;
            }
            if (t.user.empty()) {
                const char* user = std::getenv("USER");
                t.user = user ? user : "";
            }
            return t;
        }

        bool authenticate(LIBSSH2_SESSION* session, const Target& t, const std::string& secret,
                          Error& error) {
            const auto userLen = static_cast<unsigned int>(t.user.size());
            const char* list = libssh2_userauth_list(session, t.user.c_str(), userLen);
            const std::string offered = list ? list : "";
            if (libssh2_userauth_authenticated(session)) {
                return true;
            }
#if defined(__APPLE__)
            // the system ssh reads a key's passphrase from the keychain by itself; we cannot,
            // but the agent can be told to load those keys, once
            static std::once_flag keychain;
            std::call_once(keychain, [] {
                ProcessRunner::run({.args = {"/usr/bin/ssh-add", "--apple-load-keychain"},
                                    .timeout = std::chrono::seconds(5)});
            });
#endif
            if (LIBSSH2_AGENT* agent = libssh2_agent_init(session)) {
                if (libssh2_agent_connect(agent) == 0 && libssh2_agent_list_identities(agent) == 0) {
                    libssh2_agent_publickey* id = nullptr;
                    libssh2_agent_publickey* prev = nullptr;
                    while (libssh2_agent_get_identity(agent, &id, prev) == 0 &&
                           libssh2_agent_userauth(agent, t.user.c_str(), id) != 0) {
                        prev = id;
                    }
                    libssh2_agent_disconnect(agent);
                }
                libssh2_agent_free(agent);
            }
            std::vector<std::string> keys;
            if (!t.identityFile.empty()) {
                keys.push_back(t.identityFile);
            }
            for (const char* name : {"id_ed25519", "id_ecdsa", "id_rsa"}) {
                keys.push_back(home() + "/.ssh/" + name);
            }
            for (const auto& key : keys) {
                if (libssh2_userauth_authenticated(session)) {
                    break;
                }
                if (std::error_code ec; std::filesystem::exists(key, ec)) {
                    libssh2_userauth_publickey_fromfile_ex(session, t.user.c_str(), userLen, nullptr,
                                                           key.c_str(),
                                                           secret.empty() ? nullptr : secret.c_str());
                }
            }
            const std::string only = hostKey(t.typed);
            for (const auto& name : keyNames()) {
                if (libssh2_userauth_authenticated(session)) {
                    break;
                }
                if (!only.empty() && name != only) {
                    continue;
                }
                const std::string pem = Keychain::read(kKeyService, name);
                const std::string saved = Keychain::read(kPassService, name);
                std::vector<std::string> tries; // the kept passphrase, then the typed one, else none
                if (!saved.empty()) {
                    tries.push_back(saved);
                }
                if (!secret.empty() && secret != saved) {
                    tries.push_back(secret);
                }
                if (tries.empty()) {
                    tries.emplace_back();
                }
                for (const auto& pass : tries) {
                    if (libssh2_userauth_publickey_frommemory(session, t.user.c_str(), userLen, nullptr, 0,
                                                              pem.data(), pem.size(),
                                                              pass.empty() ? nullptr : pass.c_str()) == 0) {
                        if (!pass.empty() && pass != saved && gRemember) {
                            Keychain::write(kPassService, name, pass);
                        }
                        break;
                    }
                }
            }
            if (!secret.empty() && !libssh2_userauth_authenticated(session)) {
                if (offered.find("password") != std::string::npos) {
                    libssh2_userauth_password_ex(session, t.user.c_str(), userLen, secret.c_str(),
                                                 static_cast<unsigned int>(secret.size()), nullptr);
                }
                if (!libssh2_userauth_authenticated(session) &&
                    offered.find("keyboard-interactive") != std::string::npos) {
                    libssh2_userauth_keyboard_interactive_ex(session, t.user.c_str(), userLen,
                                                             answerWithSecret);
                }
            }
            if (libssh2_userauth_authenticated(session)) {
                return true;
            }
            error.needsSecret = true;
            error.message = secret.empty()
                                ? "No key was accepted for " + t.user + "@" + t.host +
                                      ". Enter the password, or the passphrase of your key."
                                : "Sign-in to " + t.user + "@" + t.host + " failed.";
            return false;
        }

        std::shared_ptr<Session> connect(const std::string& name, const std::string& secret,
                                         Error& error) {
            static std::once_flag once;
            std::call_once(once, [] { libssh2_init(0); }); // never exited: channels close late
            const Target t = resolve(name);
            auto out = std::make_shared<Session>();
            out->impl = std::make_unique<Session::Impl>();
            Session::Impl& i = *out->impl;
            i.secret = secret;
            i.host = name;
            i.lastRxMs = nowMs();
            i.sock = connectTo(t.host, t.port, error.message);
            if (i.sock == kNoSocket) {
                return nullptr;
            }
            i.session = libssh2_session_init_ex(nullptr, nullptr, nullptr, &i);
#ifndef _WIN32
            if (i.session) {
                libssh2_session_callback_set2(i.session, LIBSSH2_CALLBACK_RECV, reinterpret_cast<libssh2_cb_generic*>(&recvNoted));
            }
#endif
            if (!i.session) {
                error.message = "Could not start an ssh session";
                return nullptr;
            }
            libssh2_session_set_blocking(i.session, 1);
            libssh2_session_set_timeout(i.session, 15000);
            if (libssh2_session_handshake(i.session, i.sock) != 0) {
                error.message = "ssh handshake with " + t.host + " failed: " + lastError(i.session);
                return nullptr;
            }
            if (error.message = checkHostKey(i.session, t.host, t.port); !error.message.empty()) {
                return nullptr;
            }
            if (!authenticate(i.session, t, secret, error)) {
                return nullptr;
            }
            libssh2_session_set_blocking(i.session, 0);
            libssh2_keepalive_config(i.session, 1, 15);
            return out;
        }

        // an exec channel as newline-delimited lines
        class ChannelTransport : public acp::Transport {
        public:
            ChannelTransport(std::shared_ptr<Session> session, LIBSSH2_CHANNEL* channel,
                             std::function<void(const std::string&)> onStderr)
                : session_(std::move(session)), channel_(channel), onStderr_(std::move(onStderr)) {}

            ~ChannelTransport() override {
                close();
                retry(*session_->impl, [&] { return libssh2_channel_free(channel_); }, 2000);
            }

            bool readLine(std::string& line) override {
                Session::Impl& i = *session_->impl;
                char buf[16384];
                for (;;) {
                    if (takeLine(out_, line)) {
                        return true;
                    }
                    if (closed_) {
                        return false;
                    }
                    long n = 0, e = 0;
                    bool eof = false;
                    {
                        std::lock_guard lock(i.mutex);
                        n = libssh2_channel_read(channel_, buf, sizeof(buf));
                        if (n > 0) {
                            out_.append(buf, static_cast<size_t>(n));
                        }
                        char errBuf[4096];
                        e = libssh2_channel_read_stderr(channel_, errBuf, sizeof(errBuf));
                        if (e > 0) {
                            err_.append(errBuf, static_cast<size_t>(e));
                        }
                        eof = libssh2_channel_eof(channel_) != 0;
                        int next = 0;
                        libssh2_keepalive_send(i.session, &next);
                    }
                    for (std::string l; onStderr_ && takeLine(err_, l);) {
                        onStderr_(l);
                    }
                    const bool failed = (n < 0 && n != LIBSSH2_ERROR_EAGAIN);
                    if (failed && n != LIBSSH2_ERROR_CHANNEL_CLOSED) {
                        i.die("read failed"); // the connection itself went away
                    }
                    if (n > 0 || e > 0) {
                        continue;
                    }
                    if (failed || eof) {
                        closed_ = true;
                        continue; // one more pass: a complete line may still be buffered
                    }
                    waitSocket(i.sock);
                    if (silent(i)) {
                        i.die("no data for 45 s");
                    }
                }
            }

            bool writeLine(const std::string& line) override {
                const std::string data = line + "\n";
                size_t sent = 0;
                while (sent < data.size() && !closed_) {
                    const long n = retry(*session_->impl, [&] {
                        return static_cast<long>(
                            libssh2_channel_write(channel_, data.data() + sent, data.size() - sent));
                    });
                    if (n < 0) {
                        return false;
                    }
                    sent += static_cast<size_t>(n);
                }
                return sent == data.size();
            }

            // the remote command sees its stdin end and the channel close: agents exit on that
            void close() override {
                if (closed_.exchange(true)) {
                    return;
                }
                retry(*session_->impl, [&] { return libssh2_channel_close(channel_); }, 2000);
            }

            [[nodiscard]] bool isOpen() const override {
                return !closed_;
            }

        private:
            static bool takeLine(std::string& from, std::string& line) {
                const auto nl = from.find('\n');
                if (nl == std::string::npos) {
                    return false;
                }
                line = from.substr(0, nl);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                from.erase(0, nl + 1);
                return true;
            }

            std::shared_ptr<Session> session_;
            LIBSSH2_CHANNEL* channel_;
            std::function<void(const std::string&)> onStderr_;
            std::string out_, err_;
            std::atomic<bool> closed_{false};
        };

        // a channel with a pty: the bytes of a remote shell
        class ChannelPty : public Pty {
        public:
            ChannelPty(std::shared_ptr<Session> session, LIBSSH2_CHANNEL* channel)
                : session_(std::move(session)), channel_(channel) {}

            ~ChannelPty() override {
                close();
                retry(*session_->impl, [&] { return libssh2_channel_close(channel_); }, 2000);
                retry(*session_->impl, [&] { return libssh2_channel_free(channel_); }, 2000);
            }

            long read(char* buf, size_t size) override {
                Session::Impl& i = *session_->impl;
                while (!closed_) {
                    long n = 0;
                    bool eof = false;
                    {
                        std::lock_guard lock(i.mutex);
                        n = libssh2_channel_read(channel_, buf, size);
                        eof = libssh2_channel_eof(channel_) != 0;
                        int next = 0;
                        libssh2_keepalive_send(i.session, &next);
                    }
                    if (n > 0) {
                        return n;
                    }
                    if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) {
                        // only the link itself failing marks the session dead: one channel ending (closed, eof sent,
                        // a request failed) is that shell's business, and must not take the others down
                        if (n == LIBSSH2_ERROR_SOCKET_DISCONNECT || n == LIBSSH2_ERROR_SOCKET_RECV ||
                            n == LIBSSH2_ERROR_SOCKET_SEND || n == LIBSSH2_ERROR_SOCKET_TIMEOUT) {
                            i.die("read failed"); // the connection itself went away
                        }
                        return n;
                    }
                    if (eof) {
                        return 0;
                    }
                    waitSocket(i.sock);
                    if (silent(i)) {
                        i.die("no data for 45 s");
                    }
                }
                return 0;
            }

            bool write(const char* data, size_t size) override {
                size_t sent = 0;
                while (sent < size && !closed_) {
                    const long n = retry(*session_->impl, [&] {
                        return static_cast<long>(
                            libssh2_channel_write(channel_, data + sent, size - sent));
                    });
                    if (n < 0) {
                        return false;
                    }
                    sent += static_cast<size_t>(n);
                }
                return sent == size;
            }

            void resize(int cols, int rows) override {
                retry(*session_->impl, [&] {
                    return static_cast<long>(libssh2_channel_request_pty_size(channel_, cols, rows));
                });
            }

            void close() override {
                closed_ = true;
            }

        private:
            std::shared_ptr<Session> session_;
            LIBSSH2_CHANNEL* channel_;
            std::atomic<bool> closed_{false};
        };

        LIBSSH2_SFTP* sftp(Session::Impl& i, std::string& error) {
            if (!i.sftp) {
                i.sftp = retry(i, [&] { return libssh2_sftp_init(i.session); });
                if (!i.sftp) {
                    std::lock_guard lock(i.mutex);
                    error = "Could not open sftp: " + lastError(i.session);
                }
            }
            return i.sftp;
        }

        std::mutex cacheMutex;
        std::map<std::string, std::shared_ptr<Session>> cache;
        std::map<std::string, std::string> secrets;
        std::map<std::string, std::shared_ptr<std::mutex>> connecting; // one connect per host at a time
    } // namespace

    Forward::~Forward() {
        stop = true;
        if (acceptor.joinable()) {
            acceptor.join();
        }
        while (active > 0) { // the pumps see `stop` within a poll
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (listen != kNoSocket) {
            closeSocket(listen);
        }
    }

    namespace {
        // one browser connection: bytes between the client and a direct-tcpip channel to the host's port
        void pumpForward(Session::Impl& i, Forward& f, Socket client) {
            LIBSSH2_CHANNEL* channel = retry(i, [&] {
                return libssh2_channel_direct_tcpip_ex(i.session, "127.0.0.1", f.remotePort, "127.0.0.1", 0);
            });
            if (channel) {
                char buf[16384];
                bool open = true;
                while (open && !f.stop && !i.dead) {
                    bool idle = true;
                    if (pollSocket(client, POLLIN, 0) > 0) {
                        const auto n = ::recv(client, buf, sizeof(buf), 0);
                        open = n > 0;
                        for (long sent = 0; open && sent < n; idle = false) {
                            const long w = retry(i, [&] {
                                return static_cast<long>(libssh2_channel_write(channel, buf + sent, static_cast<size_t>(n - sent)));
                            });
                            open = w > 0;
                            sent += std::max(w, 0L);
                        }
                    }
                    long got = 0;
                    bool eof = false;
                    {
                        std::lock_guard lock(i.mutex);
                        got = libssh2_channel_read(channel, buf, sizeof(buf));
                        eof = libssh2_channel_eof(channel) != 0;
                    }
                    if (got > 0) {
                        idle = false;
                        for (long sent = 0; open && sent < got;) {
                            if (f.stop || pollSocket(client, POLLOUT, 100) <= 0) {
                                open = !f.stop;
                                continue;
                            }
                            const auto w = ::send(client, buf + sent, static_cast<size_t>(got - sent), kSendFlags);
                            open = w > 0;
                            sent += std::max<long>(static_cast<long>(w), 0);
                        }
                    } else if ((got < 0 && got != LIBSSH2_ERROR_EAGAIN) || eof) {
                        open = false;
                    }
                    if (idle && open) {
                        pollSocket(client, POLLIN, 20); // shortcut: output from the host waits up to 20 ms
                    }
                }
                retry(i, [&] { return static_cast<long>(libssh2_channel_close(channel)); }, 2000);
                retry(i, [&] { return static_cast<long>(libssh2_channel_free(channel)); }, 2000);
            }
            closeSocket(client);
        }
    } // namespace

    int Session::forward(int remotePort, std::string& error) {
        std::lock_guard lock(impl->forwardMutex);
        if (const auto at = impl->forwards.find(remotePort); at != impl->forwards.end() && !impl->dead) {
            return at->second->port;
        }
        auto f = std::make_unique<Forward>();
        f->remotePort = remotePort;
        f->listen = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // the same number here when it is free: a link keeps working as written
        bool bound = false;
        for (const int want : {remotePort, 0}) {
            addr.sin_port = htons(static_cast<uint16_t>(want));
            bound = f->listen != kNoSocket && ::bind(f->listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
            if (bound) {
                break;
            }
        }
        socklen_t len = sizeof(addr);
        if (!bound || ::listen(f->listen, 16) != 0 ||
            ::getsockname(f->listen, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            error = "Could not listen on a local port";
            return 0;
        }
        f->port = ntohs(addr.sin_port);
        Impl& i = *impl;
        Forward& ref = *f;
        f->acceptor = std::thread([&i, &ref] {
            while (!ref.stop && !i.dead) {
                if (pollSocket(ref.listen, POLLIN, 200) <= 0) {
                    continue;
                }
                const Socket client = ::accept(ref.listen, nullptr, nullptr);
                if (client == kNoSocket) {
                    continue;
                }
                ++ref.active;
                std::thread([&i, &ref, client] {
                    pumpForward(i, ref, client);
                    --ref.active;
                }).detach();
            }
        });
        const int port = f->port;
        impl->forwards[remotePort] = std::move(f);
        return port;
    }

    Session::~Session() {
        if (impl) {
            impl->forwards.clear(); // their threads use the session
        }
        if (impl && impl->session) {
            // a link that is gone must not make whoever drops the session wait on its timeouts
            const bool dead = impl->dead;
            libssh2_session_set_blocking(impl->session, dead ? 0 : 1);
            libssh2_session_set_timeout(impl->session, 2000);
            if (impl->sftp && !dead) {
                libssh2_sftp_shutdown(impl->sftp);
            }
            if (!dead) {
                libssh2_session_disconnect(impl->session, "bye");
            }
            libssh2_session_free(impl->session);
        }
        if (impl && impl->sock != kNoSocket) {
            closeSocket(impl->sock);
        }
    }

    void Session::markDead(const char* why) {
        impl->die(why);
    }

    bool Session::alive() const {
        return !impl->dead;
    }

    std::string Session::realpath(const std::string& path, std::string& error) {
        LIBSSH2_SFTP* s = sftp(*impl, error);
        if (!s) {
            return "";
        }
        char buf[4096];
        const long n = retry(*impl, [&] {
            return static_cast<long>(libssh2_sftp_realpath(s, path.c_str(), buf, sizeof(buf)));
        });
        if (n <= 0) {
            error = "No such folder: " + path;
            return "";
        }
        return std::string(buf, static_cast<size_t>(n));
    }

    std::vector<Entry> Session::list(const std::string& path, std::string& error) {
        std::vector<Entry> out;
        LIBSSH2_SFTP* s = sftp(*impl, error);
        if (!s) {
            return out;
        }
        LIBSSH2_SFTP_HANDLE* dir = retry(*impl, [&] { return libssh2_sftp_opendir(s, path.c_str()); });
        if (!dir) {
            error = "Could not open " + path;
            return out;
        }
        for (;;) {
            char name[1024];
            LIBSSH2_SFTP_ATTRIBUTES attrs{};
            const long n = retry(*impl, [&] {
                return static_cast<long>(
                    libssh2_sftp_readdir_ex(dir, name, sizeof(name), nullptr, 0, &attrs));
            });
            if (n <= 0) {
                break;
            }
            const std::string entry(name, static_cast<size_t>(n));
            if (entry == "." || entry == "..") {
                continue;
            }
            bool isDir = (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                         LIBSSH2_SFTP_S_ISDIR(attrs.permissions);
            if ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) &&
                LIBSSH2_SFTP_S_ISLNK(attrs.permissions)) {
                // a link to a folder is a folder to the user
                const std::string full = path + "/" + entry;
                LIBSSH2_SFTP_ATTRIBUTES target{};
                isDir = retry(*impl, [&] {
                            return static_cast<long>(libssh2_sftp_stat(s, full.c_str(), &target));
                        }) == 0 &&
                        LIBSSH2_SFTP_S_ISDIR(target.permissions);
            }
            out.push_back({entry, isDir});
        }
        retry(*impl, [&] { return static_cast<long>(libssh2_sftp_closedir(dir)); });
        std::ranges::sort(out, [](const Entry& a, const Entry& b) {
            return a.dir != b.dir ? a.dir : a.name < b.name;
        });
        return out;
    }

    std::vector<std::string> Session::listDirs(const std::string& path, std::string& error) {
        std::vector<std::string> out;
        for (auto& entry : list(path, error)) {
            if (entry.dir) {
                out.push_back(std::move(entry.name));
            }
        }
        return out;
    }

    std::string Session::read(const std::string& path, size_t cap, std::string& error) {
        std::string out;
        LIBSSH2_SFTP* s = sftp(*impl, error);
        if (!s) {
            return out;
        }
        LIBSSH2_SFTP_HANDLE* file =
            retry(*impl, [&] { return libssh2_sftp_open(s, path.c_str(), LIBSSH2_FXF_READ, 0); });
        if (!file) {
            error = "Could not open " + path;
            return out;
        }
        while (out.size() < cap) {
            char buf[32768];
            const long n = retry(*impl, [&] {
                return static_cast<long>(
                    libssh2_sftp_read(file, buf, std::min(sizeof(buf), cap - out.size())));
            });
            if (n < 0) {
                error = "Could not read " + path;
            }
            if (n <= 0) {
                break;
            }
            out.append(buf, static_cast<size_t>(n));
        }
        retry(*impl, [&] { return static_cast<long>(libssh2_sftp_close(file)); });
        return out;
    }

    bool Session::write(const std::string& path, const std::string& bytes, std::string& error) {
        LIBSSH2_SFTP* s = sftp(*impl, error);
        if (!s) {
            return false;
        }
        const std::string dir = path.substr(0, path.find_last_of('/'));
        retry(*impl, [&] { return static_cast<long>(libssh2_sftp_mkdir(s, dir.c_str(), 0700)); }); // there already: fine
        LIBSSH2_SFTP_HANDLE* file = retry(*impl, [&] {
            return libssh2_sftp_open(s, path.c_str(), LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC, 0600);
        });
        if (!file) {
            error = "Could not write " + path;
            return false;
        }
        size_t sent = 0;
        while (sent < bytes.size()) {
            const long n = retry(*impl, [&] {
                return static_cast<long>(libssh2_sftp_write(file, bytes.data() + sent, bytes.size() - sent));
            });
            if (n <= 0) {
                error = "Could not write " + path;
                break;
            }
            sent += static_cast<size_t>(n);
        }
        retry(*impl, [&] { return static_cast<long>(libssh2_sftp_close(file)); });
        return sent == bytes.size();
    }

    std::unique_ptr<acp::Transport> Session::exec(const std::string& command,
                                                  std::function<void(const std::string&)> onStderr,
                                                  std::string& error) {
        trace::Span traced_("ssh.exec", command.substr(0, 60), 100); // opening the channel and starting the command, when slow
        LIBSSH2_CHANNEL* channel =
            retry(*impl, [&] { return libssh2_channel_open_session(impl->session); });
        if (!channel) {
            std::lock_guard lock(impl->mutex);
            error = "Could not open an ssh channel: " + lastError(impl->session);
            impl->die("channel open failed");
            return nullptr;
        }
        const long rc = retry(*impl, [&] {
            return static_cast<long>(libssh2_channel_exec(channel, command.c_str()));
        });
        if (rc != 0) {
            error = "Could not start the command on the host";
            retry(*impl, [&] { return libssh2_channel_free(channel); }, 2000);
            return nullptr;
        }
        return std::make_unique<ChannelTransport>(shared_from_this(), channel, std::move(onStderr));
    }

    std::unique_ptr<Pty> Session::shell(int cols, int rows, const std::string& cwd,
                                        std::string& error) {
        LIBSSH2_CHANNEL* channel =
            retry(*impl, [&] { return libssh2_channel_open_session(impl->session); });
        if (!channel) {
            std::lock_guard lock(impl->mutex);
            error = "Could not open an ssh channel: " + lastError(impl->session);
            impl->die("channel open failed");
            return nullptr;
        }
        std::string dir = "'";
        for (const char c : cwd) {
            dir += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
        // ';' not '&&': a folder that is gone still gets a shell
        const std::string command = "cd " + dir + "'; exec $SHELL -l";
        const char term[] = "xterm-256color";
        const long pty = retry(*impl, [&] {
            return static_cast<long>(libssh2_channel_request_pty_ex(
                channel, term, sizeof(term) - 1, nullptr, 0, cols, rows, 0, 0));
        });
        const long rc = pty != 0 ? pty : retry(*impl, [&] {
            return static_cast<long>(libssh2_channel_exec(channel, command.c_str()));
        });
        if (rc != 0) {
            error = "Could not start a shell on the host";
            retry(*impl, [&] { return libssh2_channel_free(channel); }, 2000);
            return nullptr;
        }
        return std::make_unique<ChannelPty>(shared_from_this(), channel);
    }

    void retire(std::shared_ptr<Session> old);

    std::shared_ptr<Session> session(const std::string& host, const std::string& secret,
                                     Error& error) {
        trace::Span traced_("ssh.session", host, 5);
        std::string useSecret = secret;
        bool fromKeychain = false;
        // threads that find no session at once (the tail, the watch, git) wait for one connect rather than each making their own
        std::shared_ptr<std::mutex> turn;
        {
            std::lock_guard lock(cacheMutex);
            auto& slot = connecting[host];
            if (!slot) {
                slot = std::make_shared<std::mutex>();
            }
            turn = slot;
        }
        std::lock_guard connectTurn(*turn);
        {
            std::lock_guard lock(cacheMutex);
            if (const auto it = cache.find(host); it != cache.end() && it->second->alive()) {
                return it->second;
            }
            if (useSecret.empty()) {
                useSecret = secrets[host];
            }
        }
        // IMCODE_KEYCHAIN_SERVICE: ui checks keep their secrets apart from the user's
        const char* service = std::getenv("IMCODE_KEYCHAIN_SERVICE");
        const std::string keychain = service ? service : "imcode ssh";
        if (useSecret.empty()) { // signed in once before: the keychain has it
            useSecret = Keychain::read(keychain, host);
            fromKeychain = !useSecret.empty();
        }
        std::shared_ptr<Session> old;
        auto made = connect(host, useSecret, error);
        if (made) {
            {
                std::lock_guard lock(cacheMutex);
                old = std::exchange(cache[host], made);
                secrets[host] = useSecret;
            }
            retire(std::move(old)); // its teardown can wait on a dead socket: not under the lock, not on the caller's thread
            if (!secret.empty()) { // typed and it worked: kept for the next launch. outside the lock: the keychain can wait on a prompt, and the ui polls connected()
                Keychain::write(keychain, host, secret);
            }
        } else if (fromKeychain && error.needsSecret) {
            Keychain::remove(keychain, host); // changed since: ask again
        }
        if (!made) {
            trace::warn("ssh.failed", host + ": " + error.message.substr(0, 200));
        }
        return made;
    }

    std::string destination(const std::string& typed) {
        std::string user, host, port;
        std::string word, flag;
        auto take = [&] {
            if (word.empty()) {
                return;
            }
            if (!flag.empty()) { // the value of the option before it
                (flag == "-p" ? port : flag == "-l" ? user : word) = word;
                flag.clear();
            } else if (word == "-p" || word == "-l" || word == "-i" || word == "-o" || word == "-J") {
                flag = word;
            } else if (word != "ssh" && word.front() != '-') {
                host = word;
            }
            word.clear();
        };
        for (const char c : typed) {
            if (c == ' ' || c == '\t') {
                take();
            } else {
                word += c;
            }
        }
        take();
        if (!user.empty() && host.find('@') == std::string::npos) {
            host = user + "@" + host;
        }
        return port.empty() || host.empty() ? host : host + ":" + port;
    }

    bool connected(const std::string& host) {
        std::lock_guard lock(cacheMutex);
        const auto it = cache.find(host);
        return it != cache.end() && it->second->alive();
    }

    // the last reference to a session closes it, and that can wait on a dead socket: off the caller's thread
    void retire(std::shared_ptr<Session> old) {
        if (old) {
            std::thread([old = std::move(old)]() mutable { old.reset(); }).detach();
        }
    }

    void drop(const std::string& host) {
        std::shared_ptr<Session> old;
        {
            std::lock_guard lock(cacheMutex);
            if (const auto it = cache.find(host); it != cache.end()) {
                old = std::move(it->second);
                cache.erase(it);
            }
        }
        retire(std::move(old));
    }

    bool check(const std::string& host, std::string& error, int probeMs) {
        std::shared_ptr<Session> held;
        {
            std::lock_guard lock(cacheMutex);
            if (const auto it = cache.find(host); it != cache.end()) {
                held = it->second;
            }
        }
        // a channel round trip: a connection the network dropped fails here and is marked dead. a link that
        // went away quietly (the laptop slept) never answers: after probeMs it counts as dead
        if (held && held->alive()) {
            auto answered = std::make_shared<std::promise<void>>();
            auto waiting = answered->get_future();
            std::thread([held, answered] {
                std::string failed;
                held->exec("true", nullptr, failed);
                answered->set_value();
            }).detach();
            if (waiting.wait_for(std::chrono::milliseconds(probeMs)) != std::future_status::ready) {
                held->markDead("no answer to the probe");
            }
        }
        Error sshError;
        const bool ok = session(host, "", sshError) != nullptr;
        error = sshError.message;
        return ok;
    }

    std::vector<std::string> configHosts() {
        std::vector<std::string> out;
        const char* config = std::getenv("IMCODE_SSH_CONFIG");
        for (const auto& entry : parseSSHConfig(config ? config : "")) {
            out.push_back(entry.alias);
        }
        return out;
    }

    std::vector<std::string> keyNames() {
        std::vector<std::string> out;
        const std::string index = Keychain::read(kKeyIndex, "index");
        for (size_t at = 0; at < index.size();) {
            const size_t end = std::min(index.find('\n', at), index.size());
            if (end > at) {
                out.push_back(index.substr(at, end - at));
            }
            at = end + 1;
        }
        return out;
    }

    static void saveIndex(const std::vector<std::string>& names) {
        std::string index;
        for (const auto& name : names) {
            index += name + '\n';
        }
        Keychain::write(kKeyIndex, "index", index);
    }

    bool importKey(const std::string& name, const std::string& pem, std::string& error) {
        if (pem.find("PRIVATE KEY") == std::string::npos) {
            error = "That is not a private key (a .pub file is only the public half).";
            return false;
        }
        if (!Keychain::write(kKeyService, name, pem)) {
            error = "The keychain would not keep the key.";
            return false;
        }
        auto names = keyNames();
        if (std::ranges::find(names, name) == names.end()) {
            names.push_back(name);
            saveIndex(names);
        }
        return true;
    }

    void removeKey(const std::string& name) {
        Keychain::remove(kKeyService, name);
        Keychain::remove(kPassService, name);
        Keychain::remove(kPubService, name);
        auto names = keyNames();
        std::erase(names, name);
        saveIndex(names);
    }

    void setHostKey(const std::string& host, const std::string& name) {
        if (name.empty()) {
            Keychain::remove(kHostKeyService, host);
        } else {
            Keychain::write(kHostKeyService, host, name);
        }
    }

    void rememberPassphrases(bool on) {
        gRemember = on;
    }

    std::string generateKey(const std::string& name, std::string& error, const std::string& passphrase,
                            bool keepPassphrase) {
        std::string priv, pub;
        if (!makeKey(priv, pub, error, passphrase) || !importKey(name, priv, error)) {
            return "";
        }
        if (keepPassphrase && !passphrase.empty()) {
            Keychain::write(kPassService, name, passphrase);
        }
        Keychain::write(kPubService, name, pub);
        return pub;
    }

    std::string publicKey(const std::string& name) {
        return Keychain::read(kPubService, name);
    }

} // namespace Ssh

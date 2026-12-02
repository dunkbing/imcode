#include "remote_core.hpp"
#include "ssh.hpp"
#include "trace.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <format>
#include <cstdlib>
#include <random>

#include <zlib.h>

extern const unsigned char kCoreLinuxArm64[];
extern const std::size_t kCoreLinuxArm64Size;
extern const unsigned char kCoreLinuxX64[];
extern const std::size_t kCoreLinuxX64Size;
extern const unsigned char kCoreDarwinArm64[];
extern const std::size_t kCoreDarwinArm64Size;

namespace {
    long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::string quoted(const std::string& text) {
        std::string out = "'";
        for (const char c : text) {
            out += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
        return out + "'";
    }

    std::uint64_t fnv(const std::string& bytes) {
        std::uint64_t hash = 1469598103934665603ULL;
        for (const unsigned char c : bytes) {
            hash = (hash ^ c) * 1099511628211ULL;
        }
        return hash;
    }

    // the first line a command prints, after reading it to its end
    std::string firstLine(Ssh::Session& session, const std::string& command) {
        std::string failed, line, first;
        const auto channel = session.exec(command, nullptr, failed);
        while (channel && channel->readLine(line)) {
            if (first.empty()) {
                first = line;
            }
        }
        return first;
    }
} // namespace

RemoteCore::RemoteCore(std::string host, Store::Data& data)
    : host_(std::move(host)), data_(data), client_(data, [this](const std::string& line) {
          if (link_) {
              link_->write(line);
          }
      }) {
    client_.setHost(host_);
}

namespace {
    // the cores are embedded gzip-compressed (the app is a third of the size); empty when none is built or it is damaged
    std::string inflated(const unsigned char* data, std::size_t size) {
        std::string out;
        if (size == 0) {
            return out;
        }
        z_stream stream{};
        if (inflateInit2(&stream, 15 + 32) != Z_OK) { // zlib or gzip, by the header
            return out;
        }
        stream.next_in = const_cast<Bytef*>(data);
        stream.avail_in = static_cast<uInt>(size);
        char chunk[1 << 16];
        int status = Z_OK;
        while (status == Z_OK) {
            stream.next_out = reinterpret_cast<Bytef*>(chunk);
            stream.avail_out = sizeof(chunk);
            status = inflate(&stream, Z_NO_FLUSH);
            out.append(chunk, sizeof(chunk) - stream.avail_out);
        }
        inflateEnd(&stream);
        return status == Z_STREAM_END ? out : std::string();
    }
} // namespace

RemoteCore::~RemoteCore() = default;

RemoteCore::Opened RemoteCore::open(const std::string& host) {
    Opened out;
#ifdef _WIN32
    // shortcut: a Windows window does not put cores on other machines yet (the link over ssh is untried there); the threads run from this machine
    out.unsupported = true;
    out.error = "remote cores are not started from Windows yet";
    return out;
#endif
    Ssh::Error error;
    const auto session = Ssh::session(host, "", error);
    if (!session) {
        out.error = error.message;
        return out;
    }
    const std::string system = firstLine(*session, "uname -sm");
    if (system.empty()) { // the command failed, not the machine's answer: try again later instead of giving up on it
        out.error = "could not read the system of that machine";
        return out;
    }
    std::string bytes;
    const bool mac = system.starts_with("Darwin");
    if (system.starts_with("Linux aarch64") || system.starts_with("Linux arm64")) {
        bytes = inflated(kCoreLinuxArm64, kCoreLinuxArm64Size);
    } else if (system.starts_with("Darwin arm64")) {
        bytes = inflated(kCoreDarwinArm64, kCoreDarwinArm64Size);
    } else if (system.starts_with("Linux x86_64")) {
        bytes = inflated(kCoreLinuxX64, kCoreLinuxX64Size);
    }
    if (bytes.empty()) {
        out.unsupported = true;
        out.error = std::format("this build has no core for {}", system.empty() ? "that machine" : system);
        return out;
    }
    std::string failed;
    const std::string home = session->realpath(".", failed);
    if (home.empty()) {
        out.error = failed;
        return out;
    }
    // named by its contents: a new build puts its own beside the old one, and the old one's core keeps running until stopped
    const std::string dir = home + "/.imcode/bin";
    const std::string path = std::format("{}/imcode-core-{:016x}", dir, fnv(bytes));
    out.binary = std::format("imcode-core-{:016x}", fnv(bytes));
    // present means the right size too: a cut-off upload under the same name is put again
    auto sizeOf = [&](const std::string& command) { // what `wc -c` printed (BSD pads it), npos when nothing
        const std::string text = firstLine(*session, command);
        const size_t digit = text.find_first_of("0123456789");
        return digit == std::string::npos ? std::string::npos : static_cast<size_t>(std::strtoull(text.c_str() + digit, nullptr, 10));
    };
    const bool present = sizeOf("test -x " + quoted(path) + " && wc -c < " + quoted(path)) == bytes.size();
    trace::event("core.install", std::format("host={} version={} action={}", host, out.binary, present ? "present" : "copy"));
    if (!present) {
        trace::Span put("core.install", host, 0);
        firstLine(*session, "mkdir -p " + quoted(dir));
        const std::string temp = std::format("{}.{:x}", path, std::random_device{}());
        if (!session->write(temp, bytes, failed)) {
            firstLine(*session, "rm -f " + quoted(temp));
            out.error = "upload: " + failed;
            return out;
        }
        // the file there is as long as what was sent, or it is not installed (a full disk can cut a write short)
        if (const size_t written = sizeOf("wc -c < " + quoted(temp)); written != bytes.size()) {
            firstLine(*session, "rm -f " + quoted(temp));
            out.error = std::format("upload: {} of {} bytes arrived (is the disk full?)", written == std::string::npos ? 0 : written, bytes.size());
            return out;
        }
        const std::string done = firstLine(*session, "chmod 755 " + quoted(temp) + " && mv " + quoted(temp) + " " + quoted(path) + " && echo yes");
        if (done != "yes") {
            firstLine(*session, "rm -f " + quoted(temp));
            out.error = "install: " + done;
            return out;
        }
    }
    // keep the newest three cores (a running one is only unlinked, so it goes on), and drop temp files left by a dropped upload
    firstLine(*session, "touch " + quoted(path) + "; cd " + quoted(dir) + " && { ls -t imcode-core-????????????????; } 2>/dev/null | tail -n +4 | while read f; do rm -f \"$f\"; done;"
                        " find . -name 'imcode-core-*.*' -mmin +60 -delete 2>/dev/null; true");
    // a Mac host has the app's own core in its data folder (one core per host and user: two agents on one session would
    // both write its transcript): --start leaves a running one alone, else starts this one there, detached (macos has
    // no setsid command); the app started later finds it and attaches. Linux hosts keep their own folder
    const std::string macScript =
        "D=\"$HOME/Library/Application Support/imcode\"; mkdir -p \"$D\"; export IMCODE_DATA_DIR=\"$D\"; B=" + quoted(path) +
        "; \"$B\" --start </dev/null >>\"$D/core.log\" 2>&1 || { tail -n 5 \"$D/core.log\" >&2; exit 1; }; exec \"$B\" --connect";
    const std::string linuxScript =
        "D=$HOME/.imcode/core; mkdir -p \"$D\"; export IMCODE_DATA_DIR=\"$D\"; B=" + quoted(path) +
        "; if command -v setsid >/dev/null 2>&1; then S=setsid; else S=nohup; fi;"
        " ($S \"$B\" --core </dev/null >>\"$D/core.log\" 2>&1 &);"
        " i=0; while [ $i -lt 40 ]; do \"$B\" --connect && exit 0; i=$((i+1)); sleep 0.25; done; tail -n 5 \"$D/core.log\" >&2; exit 1";
    out.channel = session->exec("sh -c " + quoted(mac ? macScript : linuxScript), [host](const std::string& line) { trace::warn("core.stderr", host + ": " + line); }, failed);
    if (!out.channel) {
        out.error = failed;
    }
    return out;
}

void RemoteCore::opened(Opened result) {
    if (!result.channel) {
        unsupported_ = result.unsupported;
        note_ = result.error;
        trace::warn("core.remote", std::format("{}: {}", host_, note_));
        retryAt_ = nowMs() + backoffMs_;
        backoffMs_ = std::min<long long>(backoffMs_ * 2, 30000);
        return;
    }
    expected_ = std::move(result.binary);
    versionChecked_ = false;
    link_ = std::make_unique<CoreLink>(std::move(result.channel));
    link_->onArrive = [] { AcpHost::wake(); };
    note_.clear();
    client_.start();
    {
        int running = 0;
        for (const auto& t : data_.threads) {
            running += t->host == host_ && t->busy();
        }
        trace::event("core.attach", std::format("host={} turn={}", host_, running ? "running" : "idle"));
    }
}

void RemoteCore::poll() {
    if (link_) {
        for (const auto& line : link_->take()) {
            client_.feed(line);
        }
        if (client_.ready() && !versionChecked_ && !expected_.empty()) {
            // a core from an older build of this app keeps its agents; it is replaced only when nothing runs there: its
            // agents are its children, so replacing it stops them (they resume on the next message)
            versionChecked_ = true;
            const std::string& exe = client_.coreExe();
            const std::string running = exe.substr(exe.find_last_of('/') + 1);
            if (running.starts_with("imcode-core-") && running != expected_) {
                bool busy = false;
                for (const auto& t : data_.threads) {
                    busy = busy || (t->host == host_ && (t->busy() || t->starting()));
                }
                trace::event("core.install", std::format("host={} version={} action={} running={}", host_, expected_, busy ? "deferred" : "replacing", running));
                if (!busy) {
                    client_.request("server.stop", {{"ifIdle", true}});
                }
            }
        }
        if (client_.ready()) {
            backoffMs_ = 2000;
        }
        if (link_->closed()) { // the connection dropped: the core and its agents are unaffected; dial again
            const bool everReady = client_.ready();
            trace::event("core.remote.lost", std::format("{} ready={}", host_, everReady));
            client_.lost();
            link_.reset();
            note_ = everReady ? "Connection lost" : "The core there did not start (its log is core.log in its data folder)";
            retryAt_ = nowMs() + backoffMs_;
        }
        return;
    }
    op_.check([this](Opened result) { opened(std::move(result)); });
    if (!op_.isRunning() && !unsupported_ && nowMs() >= retryAt_) {
        if (Ssh::connected(host_)) { // the app's own connection: this never asks for a password
            op_.start([host = host_] { return open(host); });
        } else {
            retryAt_ = nowMs() + 2000;
        }
    }
}

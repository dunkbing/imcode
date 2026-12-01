#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <ctime>

// a timing log for finding slow steps: one line per event or timed span, in <data dir>/trace.log
// (the run before it is kept as trace.prev.log). header only, safe from any thread. it holds
// names, sizes, paths and durations, never message text. IMCODE_TRACE=0 turns it off.
namespace trace {
    namespace detail {
        inline std::mutex mu;
        inline std::FILE* file = nullptr;
        inline std::filesystem::path path; // trace.log
        inline std::string header;         // the env lines: written again in front of a cut copy
        inline size_t written = 0;         // bytes in this file: past maxBytes it becomes trace.prev.log
        inline constexpr size_t maxBytes = 5u << 20;
        inline const auto start = std::chrono::steady_clock::now();
        inline std::atomic<int> nextThread{0};
        inline double lastAt = -1, lastSlept = 0; // the last line's time, and the sleep counter then (under mu)

        inline int threadTag() {
            thread_local const int tag = nextThread++; // 0 is the first thread to log: the ui
            return tag;
        }
    } // namespace detail

    [[nodiscard]] inline double nowMs() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - detail::start).count();
    }

    // how long the machine has slept in this run (ms). steady_clock counts sleep on macOS (CLOCK_MONOTONIC_RAW),
    // so the wake of a laptop is seen as the clock that counts sleep running ahead of the one that does not
    [[nodiscard]] inline double sleptMs() {
#if defined(__APPLE__)
        return static_cast<double>(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e6;
#elif defined(__linux__)
        timespec boot{}, mono{};
        clock_gettime(CLOCK_BOOTTIME, &boot);
        clock_gettime(CLOCK_MONOTONIC, &mono);
        return static_cast<double>(boot.tv_sec - mono.tv_sec) * 1e3 + static_cast<double>(boot.tv_nsec - mono.tv_nsec) / 1e6;
#else
        return 0; // shortcut: Windows has no cheap counter that leaves sleep out; no wake is seen there
#endif
    }

    [[nodiscard]] inline std::string wallClock() {
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
        return buf;
    }

    inline void open(const std::filesystem::path& dir) {
        if (const char* off = std::getenv("IMCODE_TRACE"); off && std::string_view(off) == "0") {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::rename(dir / "trace.log", dir / "trace.prev.log", ec);
        std::lock_guard lock(detail::mu);
        detail::file = std::fopen((dir / "trace.log").string().c_str(), "w");
        detail::path = dir / "trace.log";
    }

    [[nodiscard]] inline bool enabled() {
        return detail::file != nullptr;
    }

    // the end of this run's log, from the start of a line: at most maxBytes, so it fits a clipboard
    [[nodiscard]] inline std::string tail(size_t maxBytes) {
        std::ifstream in(detail::path, std::ios::binary | std::ios::ate);
        if (!in) {
            return {};
        }
        const auto size = static_cast<size_t>(in.tellg());
        const size_t from = size > maxBytes ? size - maxBytes : 0;
        in.seekg(static_cast<std::streamoff>(from));
        std::string text(size - from, '\0');
        in.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (from > 0) { // began mid-line: drop that part, and say what it came from
            if (const size_t nl = text.find('\n'); nl != std::string::npos) {
                text.erase(0, nl + 1);
            }
            std::lock_guard lock(detail::mu);
            text = detail::header + "(the log was cut: its first lines are left out)\n" + text;
        }
        return text;
    }

    inline void line(std::string_view text) {
        if (!detail::file) {
            return;
        }
        const double at = nowMs();
        const int tag = detail::threadTag();
        std::lock_guard lock(detail::mu);
        // a long silence in the log: the wall clock and how much of it was sleep say whether the process was asleep
        if (detail::lastAt >= 0 && at - detail::lastAt > 5000) {
            const double slept = sleptMs();
            detail::written += static_cast<size_t>(std::fprintf(detail::file, "%9.1f t%d gap  ms=%.0f slept_ms=%.0f wall=%s\n", at, tag,
                                                                at - detail::lastAt, slept - detail::lastSlept, wallClock().c_str()));
        }
        detail::lastAt = at;
        detail::lastSlept = sleptMs();
        if (detail::written > detail::maxBytes) { // this file becomes trace.prev.log; the new one starts with the env lines
            std::fclose(detail::file);
            std::error_code ec;
            std::filesystem::rename(detail::path, detail::path.parent_path() / "trace.prev.log", ec);
            detail::file = std::fopen(detail::path.string().c_str(), "w");
            detail::written = 0;
            if (!detail::file) {
                return;
            }
            detail::written += static_cast<size_t>(std::fprintf(detail::file, "%s", detail::header.c_str()));
        }
        detail::written += static_cast<size_t>(
            std::fprintf(detail::file, "%9.1f t%d %.*s\n", at, tag, static_cast<int>(text.size()), text.data()));
        std::fflush(detail::file);
    }

    // a point in time: what the user did, or something that happened
    inline void event(std::string_view name, std::string_view detail = {}) {
        if (!detail::file) {
            return;
        }
        line(detail.empty() ? std::string(name) : std::format("{}  {}", name, detail));
    }

    // something the user did, by name: `grep "act "` gives the session as a story
    inline void act(std::string_view name, std::string_view detail = {}) {
        if (detail::file) {
            line(std::format("act  {}  {}", name, detail));
        }
    }

    // a failure or warning, in one greppable form: `grep WARN`
    inline void warn(std::string_view kind, std::string_view detail = {}) {
        if (detail::file) {
            line(std::format("WARN  {}  {}", kind, detail));
        }
    }

    // what this run is on, as key=value fields: kept, and put in front of a copy of the log that
    // starts later than the log did, so a pasted trace says what it came from
    inline void env(std::string_view fields) {
        if (!detail::file) {
            return;
        }
        line(std::format("env  {}", fields));
        std::lock_guard lock(detail::mu);
        detail::header += std::format("env  {}\n", fields);
    }

    // a timed step: logs its duration when it ends (only if it took at least minMs)
    class Span {
    public:
        explicit Span(std::string name, std::string info = {}, double minMs = 0)
            : name_(std::move(name)), info_(std::move(info)), minMs_(minMs), began_(nowMs()) {}
        Span(const Span&) = delete;
        Span& operator=(const Span&) = delete;
        ~Span() {
            end();
        }
        void note(std::string_view more) { // add to what is logged at the end
            if (!info_.empty()) {
                info_ += ' ';
            }
            info_ += more;
        }
        void force() { // log it whatever it took
            minMs_ = 0;
        }
        void end() {
            if (done_) {
                return;
            }
            done_ = true;
            const double took = nowMs() - began_;
            if (detail::file && took >= minMs_) {
                line(std::format("{}  {:.1f} ms  {}", name_, took, info_));
            }
        }

    private:
        std::string name_, info_;
        double minMs_;
        double began_;
        bool done_ = false;
    };
} // namespace trace

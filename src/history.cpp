#include "history.hpp"
#include "trace.hpp"
#include "home.hpp"
#include "ssh.hpp"
#include "text.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <format>
#include <iterator>
#include <thread>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace History {

    namespace {
        // the first text block of a message's content (a string, or blocks with "text")
        std::string textOf(const json& content) {
            if (content.is_string()) {
                return content.get<std::string>();
            }
            for (const auto& block : content.is_array() ? content : json::array()) {
                if (block.contains("text") && block["text"].is_string()) {
                    return block["text"].get<std::string>();
                }
            }
            return "";
        }

        // what the user asked first; injected context and commands start with a tag or a
        // heading and are not it
        bool takeTitle(const std::string& text, Found& out) {
            if (text.empty() || text.front() == '<' || text.front() == '#') {
                return false;
            }
            out.title = cut(text.substr(0, text.find('\n')), 80);
            return true;
        }

        // folder, session id and first prompt from the head of a session file
        bool readHead(std::istream& in, Found& out) {
            int lines = 0;
            for (std::string line; std::getline(in, line) && lines < 400; ++lines) {
                const json row = json::parse(line, nullptr, false);
                if (!row.is_object()) {
                    continue;
                }
                const std::string type = row.value("type", "");
                const json payload = row.value("payload", json::object());
                if (type == "session_meta") { // codex
                    out.cwd = payload.value("cwd", "");
                    out.sessionId = payload.value("id", "");
                } else if (type == "response_item" && payload.value("role", "") == "user") {
                    if (takeTitle(textOf(payload.value("content", json())), out)) {
                        break;
                    }
                } else if (out.cwd.empty() && row.contains("cwd") && row["cwd"].is_string()) {
                    out.cwd = row["cwd"].get<std::string>(); // claude code: on every row
                }
                if (type == "user" && !row.value("isMeta", false) && row.contains("message") &&
                    takeTitle(textOf(row["message"].value("content", json())), out)) {
                    break;
                }
            }
            return !out.cwd.empty() && !out.sessionId.empty() && !out.title.empty();
        }

        long long modified(const fs::path& file) {
            // file time to unix time, by the distance from now on both clocks
            std::error_code ec;
            return std::chrono::duration_cast<std::chrono::seconds>(
                       (std::chrono::system_clock::now() +
                        (fs::last_write_time(file, ec) - fs::file_time_type::clock::now()))
                           .time_since_epoch())
                .count();
        }
    } // namespace

    std::string transcript(const std::string& agentId, const std::string& cwd, const std::string& sessionId) {
        trace::Span traced_("history.transcript-lookup", agentId + " " + sessionId.substr(0, 8), 50); // asked every second per watched thread: only a slow one is worth a line
        const char* home = homeEnv();
        const fs::path base = home ? home : "";
        std::error_code ec;
        if (agentId == "claude-code") {
            // the folder's path with every character but letters and digits as "-"
            std::string folder = cwd;
            for (char& c : folder) {
                c = std::isalnum(static_cast<unsigned char>(c)) ? c : '-';
            }
            const fs::path file = base / ".claude" / "projects" / folder / (sessionId + ".jsonl");
            return fs::exists(file, ec) ? file.string() : "";
        }
        if (agentId == "codex" && !sessionId.empty()) {
            // rollout-<time>-<session>.jsonl under <year>/<month>/<day>: what was found stays found,
            // and the walk starts at the newest folders (a conversation you reopen is a recent one)
            static std::mutex mu;
            static std::map<std::string, std::string> known;
            {
                std::lock_guard lock(mu);
                if (const auto it = known.find(sessionId); it != known.end() && fs::exists(it->second, ec)) {
                    return it->second;
                }
            }
            const auto newestFirst = [&](const fs::path& dir) {
                std::vector<fs::path> names;
                for (const auto& entry : fs::directory_iterator(dir, ec)) {
                    names.push_back(entry.path());
                }
                std::ranges::sort(names, std::greater<>{});
                return names;
            };
            for (const auto& year : newestFirst(base / ".codex" / "sessions")) {
                for (const auto& month : newestFirst(year)) {
                    for (const auto& day : newestFirst(month)) {
                        for (const auto& file : newestFirst(day)) {
                            if (file.filename().string().ends_with(sessionId + ".jsonl")) {
                                std::lock_guard lock(mu);
                                return known[sessionId] = file.string();
                            }
                        }
                    }
                }
            }
        }
        return "";
    }

    long long quietFor(const std::string& path) {
        std::error_code ec;
        if (path.empty() || !fs::exists(path, ec)) {
            return 1'000'000'000;
        }
        return std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() -
                                                                fs::last_write_time(path, ec))
            .count();
    }

    std::vector<Entry> readFrom(const std::string& agentId, const std::string& path, size_t& offset) {
        trace::Span traced_("history.read-from", std::filesystem::path(path).filename().string() + " offset=" + std::to_string(offset), 1);
        std::vector<Entry> out;
        // at most a few megabytes a call, read in one go: a long conversation (screenshots in
        // it) runs to a hundred megabytes and is taken a piece at a time
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        const auto size = static_cast<size_t>(std::max<std::streamoff>(0, in.tellg()));
        if (offset >= size) {
            return out;
        }
        std::string chunk(std::min(size - offset, maxRead), '\0');
        in.seekg(static_cast<std::streamoff>(offset));
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        chunk.resize(static_cast<size_t>(in.gcount()));
        // only complete lines: the writer may be in the middle of one
        const size_t end = chunk.rfind('\n');
        if (end == std::string::npos) {
            if (chunk.size() == maxRead) {
                offset += chunk.size(); // one enormous line (a picture): the rest of it fails to parse, and is left out
            }
            return out;
        }
        offset += end + 1;
        return parse(agentId, chunk.substr(0, end + 1));
    }

    std::vector<Entry> parse(const std::string& agentId, const std::string& chunk) {
        std::vector<Entry> out;
        // a slash command the user ran is stored as tags: shown the way it was typed
        const auto command = [](const std::string& text) -> std::string {
            constexpr std::string_view name = "<command-name>", nameEnd = "</command-name>", args = "<command-args>",
                                       argsEnd = "</command-args>";
            if (!text.starts_with(name)) {
                return {};
            }
            const size_t close = text.find(nameEnd);
            if (close == std::string::npos) {
                return {};
            }
            std::string shownText = text.substr(name.size(), close - name.size());
            const size_t from = text.find(args);
            const size_t to = text.find(argsEnd);
            if (from != std::string::npos && to != std::string::npos && to > from + args.size()) {
                shownText += " " + text.substr(from + args.size(), to - from - args.size());
            }
            return shownText;
        };
        const auto shown = [](const std::string& text) { // injected context starts with a tag or a heading
            return !text.empty() && text.front() != '<' && !text.starts_with("# AGENTS.md");
        };
        std::map<std::string, size_t> calls; // tool call id -> its entry here: its result may follow in this chunk
        const auto result = [&](const std::string& id, const std::string& text) {
            if (const auto found = calls.find(id); found != calls.end() && !text.empty()) {
                out[found->second].output = text.size() > 20000 ? text.substr(0, 20000) + "\n..." : text;
            }
        };
        for (size_t at = 0; at < chunk.size();) {
            size_t stop = chunk.find('\n', at);
            if (stop == std::string::npos) {
                stop = chunk.size();
            }
            const json row = json::parse(chunk.substr(at, stop - at), nullptr, false);
            at = stop + 1;
            if (!row.is_object()) {
                continue;
            }
            const std::string type = row.value("type", "");
            if (agentId == "codex" && type == "response_item") {
                const json p = row.value("payload", json::object());
                const std::string kind = p.value("type", "");
                if (kind == "message") {
                    const std::string role = p.value("role", "");
                    std::string text;
                    for (const auto& block : p.value("content", json::array())) {
                        text += block.value("text", "");
                    }
                    if (role == "user" && shown(text)) {
                        out.push_back({Entry::Kind::User, text});
                    } else if (role == "assistant" && !text.empty()) {
                        out.push_back({Entry::Kind::Assistant, text});
                    }
                } else if (kind == "function_call_output" || kind == "custom_tool_call_output") {
                    result(p.value("call_id", ""), p.contains("output") && p["output"].is_string() ? p["output"].get<std::string>() : "");
                } else if (kind == "function_call" || kind == "custom_tool_call" || kind == "local_shell_call") {
                    std::string title = p.value("name", "tool");
                    const std::string args = p.contains("arguments") && p["arguments"].is_string() ? p["arguments"].get<std::string>()
                                             : p.contains("input") && p["input"].is_string()       ? p["input"].get<std::string>()
                                                                                                   : "";
                    if (!args.empty()) {
                        title += " " + cut(args.substr(0, args.find('\n')), 120);
                    }
                    calls[p.value("call_id", "")] = out.size();
                    out.push_back({Entry::Kind::Tool, title});
                }
            } else if (agentId == "claude-code" && (type == "user" || type == "assistant") &&
                       !row.value("isMeta", false) && row.contains("message")) {
                const json content = row["message"].value("content", json());
                if (content.is_string()) {
                    const std::string text = content.get<std::string>();
                    if (type == "user") {
                        if (const std::string typed = command(text); !typed.empty()) {
                            out.push_back({Entry::Kind::User, typed});
                        } else if (shown(text)) {
                            out.push_back({Entry::Kind::User, text});
                        }
                    }
                    continue;
                }
                for (const auto& block : content.is_array() ? content : json::array()) {
                    const std::string kind = block.value("type", "");
                    if (kind == "text" && block.contains("text")) {
                        const std::string text = block["text"].get<std::string>();
                        if (type == "assistant") {
                            out.push_back({Entry::Kind::Assistant, text});
                        } else if (shown(text)) {
                            out.push_back({Entry::Kind::User, text});
                        }
                    } else if (kind == "tool_result") {
                        std::string text;
                        const json body = block.value("content", json());
                        if (body.is_string()) {
                            text = body.get<std::string>();
                        } else {
                            for (const auto& part : body.is_array() ? body : json::array()) {
                                text += part.value("text", "");
                            }
                        }
                        result(block.value("tool_use_id", ""), text);
                    } else if (kind == "tool_use") {
                        std::string title = block.value("name", "tool");
                        const json input = block.value("input", json::object());
                        for (const char* key : {"command", "file_path", "path", "pattern", "description"}) {
                            if (input.contains(key) && input[key].is_string()) {
                                const std::string v = input[key].get<std::string>();
                                title += " " + cut(v.substr(0, v.find('\n')), 120);
                                break;
                            }
                        }
                        calls[block.value("id", "")] = out.size();
                        out.push_back({Entry::Kind::Tool, title});
                    }
                }
            }
        }
        return out;
    }

    std::vector<Found> scan(int perFolder) {
        trace::Span traced_("history.scan-local", "", 0);
        const char* home = homeEnv();
        const fs::path base = home ? home : "";
        std::error_code ec;
        // every session file with its agent, newest first
        std::vector<std::pair<fs::path, const char*>> files;
        for (const auto& entry :
             fs::recursive_directory_iterator(base / ".claude" / "projects", ec)) {
            // a folder's own sessions only: deeper files are subagent logs
            if (entry.path().extension() == ".jsonl" &&
                entry.path().parent_path().parent_path() == base / ".claude" / "projects") {
                files.emplace_back(entry.path(), "claude-code");
            }
        }
        for (const auto& entry : fs::recursive_directory_iterator(base / ".codex" / "sessions", ec)) {
            if (entry.path().extension() == ".jsonl") {
                files.emplace_back(entry.path(), "codex");
            }
        }
        std::vector<std::pair<long long, size_t>> order;
        for (size_t i = 0; i < files.size(); ++i) {
            order.emplace_back(modified(files[i].first), i);
        }
        std::ranges::sort(order, std::greater<>());

        std::vector<Found> out;
        std::map<std::string, int> taken; // per agent and folder
        for (const auto& [when, i] : order) {
            Found found;
            found.agentId = files[i].second;
            found.updatedAt = when;
            if (found.agentId == "claude-code") {
                found.sessionId = files[i].first.stem().string();
            }
            std::ifstream in(files[i].first);
            if (!readHead(in, found) || !fs::is_directory(found.cwd, ec) ||
                ++taken[found.agentId + "\n" + found.cwd] > perFolder) {
                continue;
            }
            out.push_back(std::move(found));
        }
        return out;
    }


    namespace {
        // shell words: ' becomes '\'' inside single quotes
        std::string quoted(const std::string& text) {
            std::string out = "'";
            for (const char c : text) {
                out += c == '\'' ? std::string("'\\''") : std::string(1, c);
            }
            return out + "'";
        }

        std::string runOn(const std::string& host, const std::string& script) {
            Ssh::Error error;
            const auto session = Ssh::session(host, "", error);
            std::string failed, out;
            // sh -c: the host's login shell may be zsh, which fails a whole command on an unmatched glob
            auto lines = session ? session->exec("sh -c " + quoted(script), nullptr, failed) : nullptr;
            for (std::string line; lines && lines->readLine(line);) {
                out += line + "\n";
            }
            return out;
        }
    } // namespace

    std::vector<Found> parseRemote(const std::string& output, int perFolder) {
        struct File {
            std::string path, head;
            long long when = 0;
        };
        std::vector<File> files;
        std::istringstream in(output);
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with("@@imcode\t")) {
                const size_t tab = line.find('\t', 9);
                if (tab == std::string::npos) {
                    continue;
                }
                files.push_back({line.substr(tab + 1), "", std::atoll(line.substr(9, tab - 9).c_str())});
            } else if (!files.empty()) {
                files.back().head += line + "\n";
            }
        }
        std::ranges::stable_sort(files, std::greater<>{}, &File::when);
        std::vector<Found> out;
        std::map<std::string, int> taken;
        for (const auto& file : files) {
            Found found;
            found.updatedAt = file.when;
            found.agentId = file.path.find("/.claude/") != std::string::npos ? "claude-code" : "codex";
            if (found.agentId == "claude-code") {
                found.sessionId = fs::path(file.path).stem().string();
            }
            std::istringstream head(file.head);
            if (!readHead(head, found) || ++taken[found.agentId + "\n" + found.cwd] > perFolder) {
                continue;
            }
            out.push_back(std::move(found));
        }
        return out;
    }

    std::vector<Found> scanRemote(const std::string& host, int perFolder) {
        trace::Span traced_("history.scan-remote", host, 0);
        // the newest session files, each with its first lines (long lines cut: a picture in one)
        const std::string list =
            "ls -t \"$HOME\"/.claude/projects/*/*.jsonl \"$HOME\"/.codex/sessions/*/*/*/rollout-*.jsonl 2>/dev/null"
            " | head -100 | while IFS= read -r f; do"
            " t=$(stat -c %Y \"$f\" 2>/dev/null || stat -f %m \"$f\" 2>/dev/null);"
            " printf '@@imcode\\t%s\\t%s\\n' \"$t\" \"$f\"; head -n 80 \"$f\" | cut -c1-1500; done";
        auto found = parseRemote(runOn(host, list), perFolder);
        // only folders that are still there
        std::string check = "for d in";
        std::set<std::string> folders;
        for (const auto& f : found) {
            if (folders.insert(f.cwd).second) {
                check += " " + quoted(f.cwd);
            }
        }
        if (folders.empty()) {
            return {};
        }
        check += "; do [ -d \"$d\" ] && printf '%s\\n' \"$d\"; done";
        std::set<std::string> there;
        std::istringstream lines(runOn(host, check));
        for (std::string line; std::getline(lines, line);) {
            there.insert(line);
        }
        std::erase_if(found, [&](const Found& f) { return !there.contains(f.cwd); });
        return found;
    }

    std::vector<Found> scanRemoteProjects(const std::string& host, const std::vector<std::string>& cwds, int perFolder) {
        trace::Span traced_("history.scan-remote-projects", host, 0);
        if (cwds.empty()) {
            return {};
        }
        // claude names a project's folder after its path (every character that is not a letter or digit becomes -):
        // the newest files of each project, and codex's newest overall (its folders are by date)
        std::string list = "{ for d in";
        for (const auto& cwd : cwds) {
            std::string name;
            for (const char c : cwd) {
                name += std::isalnum(static_cast<unsigned char>(c)) ? c : '-';
            }
            list += " \"$HOME\"/.claude/projects/" + quoted(std::as_const(name));
        }
        list += "; do ls -t \"$d\"/*.jsonl 2>/dev/null | head -" + std::to_string(perFolder) + "; done;"
                " ls -t \"$HOME\"/.codex/sessions/*/*/*/rollout-*.jsonl 2>/dev/null | head -60; } | while IFS= read -r f; do"
                " t=$(stat -c %Y \"$f\" 2>/dev/null || stat -f %m \"$f\" 2>/dev/null);"
                " printf '@@imcode\\t%s\\t%s\\n' \"$t\" \"$f\"; head -n 80 \"$f\" | cut -c1-1500; done";
        auto found = parseRemote(runOn(host, list), perFolder);
        std::erase_if(found, [&](const Found& f) { return std::ranges::find(cwds, f.cwd) == cwds.end(); });
        return found;
    }

    namespace {
        std::function<std::string(const std::string&, const std::string&)> runner; // tests: a local shell instead of ssh
        fs::path cacheDir;
        std::atomic<int> foreground{0}; // fetches the user is waiting for: the prefetch queue steps aside
        constexpr std::uintmax_t kCacheLimit = 50ull * 1024 * 1024;

        std::string runRemote(const std::string& host, const std::string& script) {
            return runner ? runner(host, script) : runOn(host, script);
        }

        fs::path cacheFile(const std::string& host, const std::string& session) {
            std::uint64_t hash = 1469598103934665603ULL;
            for (const unsigned char c : host + "\n" + session) {
                hash = (hash ^ c) * 1099511628211ULL;
            }
            return cacheDir / (std::format("{:016x}", hash) + ".tail");
        }

        // where the session's file is on the host; empty when this agent is not read this way
        std::string remoteFile(const std::string& agentId, const std::string& cwd, const std::string& session) {
            std::string folder = cwd;
            for (char& c : folder) {
                c = std::isalnum(static_cast<unsigned char>(c)) ? c : '-';
            }
            const bool safe = std::ranges::all_of(session, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; });
            if (agentId != "claude-code" || session.empty() || !safe) {
                return {};
            }
            return "$HOME/.claude/projects/" + folder + "/" + session + ".jsonl";
        }

        // the cache stays under its limit: the least recently used files go first
        void trimCache() {
            std::error_code ec;
            std::vector<std::pair<fs::file_time_type, fs::path>> files;
            std::uintmax_t total = 0;
            for (const auto& e : fs::directory_iterator(cacheDir, ec)) {
                if (e.is_regular_file(ec)) {
                    files.emplace_back(e.last_write_time(ec), e.path());
                    total += e.file_size(ec);
                }
            }
            std::ranges::sort(files);
            for (size_t i = 0; total > kCacheLimit && i < files.size(); ++i) {
                total -= fs::file_size(files[i].second, ec);
                fs::remove(files[i].second, ec);
            }
        }

        void store(const std::string& host, const std::string& session, const Tail& tail) {
            if (cacheDir.empty() || tail.text.empty()) {
                return;
            }
            std::error_code ec;
            fs::create_directories(cacheDir, ec);
            const fs::path file = cacheFile(host, session);
            const fs::path temp = file.string() + ".tmp";
            {
                std::ofstream out(temp, std::ios::binary | std::ios::trunc);
                out << "imcode-tail 1 " << tail.size << " " << std::time(nullptr) << "\n" << tail.text;
            }
            fs::rename(temp, file, ec);
            trimCache();
        }
    } // namespace

    void setCacheDir(const std::filesystem::path& dir) {
        cacheDir = dir;
    }

    void clearCache() {
        std::error_code ec;
        if (!cacheDir.empty()) {
            fs::remove_all(cacheDir, ec);
        }
    }

    void setRunner(std::function<std::string(const std::string&, const std::string&)> run) {
        runner = std::move(run);
    }

    Tail cachedTail(const std::string& host, const std::string& agentId, const std::string& cwd, const std::string& session) {
        Tail tail;
        if (cacheDir.empty() || remoteFile(agentId, cwd, session).empty()) {
            return tail;
        }
        const fs::path file = cacheFile(host, session);
        std::ifstream in(file, std::ios::binary);
        std::string magic, version;
        long long size = -1, wrote = 0;
        if (!(in >> magic >> version >> size >> wrote) || magic != "imcode-tail" || version != "1" || in.get() != '\n') {
            return tail;
        }
        tail.text.assign(std::istreambuf_iterator<char>(in), {});
        if (tail.text.empty() || tail.text.back() != '\n') {
            tail.text.clear();
            return tail;
        }
        tail.size = size;
        tail.ageSeconds = std::max(0LL, static_cast<long long>(std::time(nullptr)) - wrote);
        tail.ok = true;
        std::error_code ec;
        fs::last_write_time(file, fs::file_time_type::clock::now(), ec); // used lately
        return tail;
    }

    Tail refreshTail(const std::string& host, const std::string& agentId, const std::string& cwd, const std::string& session,
                     const Tail& have, size_t bytes, bool background) {
        trace::Span traced_("history.remote-tail", host, 0);
        Tail out;
        const std::string path = remoteFile(agentId, cwd, session);
        if (path.empty()) {
            return out;
        }
        struct Waiting {
            bool on;
            explicit Waiting(bool b) : on(!b) { foreground += on; }
            ~Waiting() { foreground -= on; }
        } waiting(background);
        const long long off = have.ok ? have.size : -1;
        // the size first; then what grew since `off` (when it fits), else the end of the file
        const std::string script = "f=\"" + path + "\"; s=$(stat -c %s \"$f\" 2>/dev/null || stat -f %z \"$f\" 2>/dev/null) || exit 0; echo \"$s\";"
                                   " O=" + std::to_string(off) + "; N=" + std::to_string(bytes) + ";"
                                   " if [ \"$O\" -ge 0 ] && [ \"$s\" -ge \"$O\" ] && [ $((s-O)) -le \"$N\" ]; then"
                                   " [ \"$s\" -gt \"$O\" ] && tail -c +$((O+1)) \"$f\"; else tail -c \"$N\" \"$f\"; fi";
        const std::string reply = runRemote(host, script);
        const size_t nl = reply.find('\n');
        if (nl == std::string::npos) {
            return out;
        }
        const long long size = std::atoll(reply.c_str());
        std::string body = reply.substr(nl + 1);
        out.replaced = off < 0 || size < off || size - off > static_cast<long long>(bytes);
        // runOn ends every line with a newline: one more than the file has when its last line is unfinished
        const long long expected = out.replaced ? std::min<long long>(size, static_cast<long long>(bytes)) : size - off;
        if (static_cast<long long>(body.size()) == expected + 1) {
            body.pop_back();
        }
        // only whole lines are kept: the offset stops before an unfinished one, which the next read gets whole
        const size_t last = body.rfind('\n');
        const size_t keep = last == std::string::npos ? 0 : last + 1;
        const long long partial = static_cast<long long>(body.size() - keep);
        body.resize(keep);
        out.size = size - partial;
        out.ok = true;
        out.delta = out.replaced ? std::string() : body;
        out.text = out.replaced ? std::move(body) : have.text + body;
        if (out.text.size() > bytes) { // the front goes, from a line start
            const size_t from = out.text.find('\n', out.text.size() - bytes);
            out.text = from == std::string::npos ? std::string() : out.text.substr(from + 1);
        }
        store(host, session, out);
        return out;
    }

    namespace {
        struct Job {
            std::string host, agentId, cwd, session;
        };
        struct Queue {
            std::mutex mutex;
            std::condition_variable wake;
            std::deque<Job> jobs;
            std::map<std::string, std::chrono::steady_clock::time_point> asked; // one try per session in a while
            bool running = false;
        };

        void work(Queue* q) {
            for (;;) {
                Job job;
                {
                    std::unique_lock lock(q->mutex);
                    q->wake.wait(lock, [&] { return !q->jobs.empty(); });
                    job = std::move(q->jobs.front());
                    q->jobs.pop_front();
                }
                while (foreground > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                const Tail have = cachedTail(job.host, job.agentId, job.cwd, job.session);
                const double from = trace::nowMs();
                const Tail got = refreshTail(job.host, job.agentId, job.cwd, job.session, have, 512 * 1024, true);
                trace::event("history.prefetch", std::format("{} {} ok={} {} bytes {:.0f} ms", job.host, job.session.substr(0, 8), got.ok,
                                                              got.text.size(), trace::nowMs() - from));
            }
        }
    } // namespace

    void prefetch(const std::string& host, const std::string& agentId, const std::string& cwd, const std::string& session) {
        if (cacheDir.empty() || remoteFile(agentId, cwd, session).empty()) {
            return;
        }
        static Queue* q = new Queue; // lives to the end of the process: its thread is detached
        const std::string key = host + "\n" + session;
        const auto now = std::chrono::steady_clock::now();
        {
            const std::lock_guard lock(q->mutex);
            auto [it, fresh] = q->asked.try_emplace(key, now);
            if (!fresh && now - it->second < std::chrono::seconds(60)) {
                return;
            }
            it->second = now;
            q->jobs.push_back({host, agentId, cwd, session});
            if (!std::exchange(q->running, true)) {
                std::thread(work, q).detach();
            }
        }
        q->wake.notify_one();
    }
} // namespace History

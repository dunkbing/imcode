#include "thread.hpp"
#include <thread>
#include "text.hpp"

#include "acp_host/registry.hpp"
#include "git.hpp"
#include "history.hpp"
#include "trace.hpp"
#include "remote.hpp"
#include "ssh.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <ctime>
#include <utility>

using json = nlohmann::json;

Thread::Thread(std::string cwd_, std::string agentId_, std::string host_)
    : cwd(std::move(cwd_)), agentId(std::move(agentId_)), host(std::move(host_)) {
    seedConfig();
}

std::map<std::string, std::vector<acp::ConfigOption>>& Thread::optionCache() {
    static std::map<std::string, std::vector<acp::ConfigOption>> cache;
    return cache;
}

void Thread::seedConfig() {
    const auto cached = optionCache().find(host + "|" + agentId);
    if (cached == optionCache().end()) {
        return;
    }
    config = cached->second;
    for (auto& option : config) { // what the user last picked for this agent shows as the current value
        const auto want = wanted.find(option.id);
        if (want != wanted.end() && option.type == "select" &&
            std::ranges::any_of(option.options, [&](const auto& o) { return o.value == want->second; }) &&
            !(option.category == "mode" && riskyMode(want->second))) {
            option.currentValue = want->second;
        }
    }
}

void Thread::add(Item item) {
    items.push_back(std::move(item));
    ++revision_;
}

std::string Thread::underProject(std::string path) const {
    // the agent may name the folder through a symlink (/tmp is /private/tmp)
    for (const std::string& root : {cwd, "/private" + cwd}) {
        if (path.starts_with(root + "/")) {
            path.erase(0, root.size() + 1);
            break;
        }
    }
    return path;
}

namespace {
    // the line under a turn: what it changed in the folder; none when nothing did
    std::optional<Item> turnChanges(const std::string& host, const std::string& cwd, const std::string& before) {
        const std::string after = Git::snapshot(host, cwd);
        if (after.empty() || after == before) {
            return std::nullopt;
        }
        Item item{.kind = Item::Kind::TurnChanges, .treeFrom = before, .treeTo = after};
        for (const auto& change : Git::changes(host, cwd, before, after)) {
            ++item.filesChanged;
            item.linesAdded += std::max(0, change.added);
            item.linesRemoved += std::max(0, change.removed);
        }
        if (item.filesChanged == 0) {
            return std::nullopt;
        }
        return item;
    }

    // the mime type of a picture the agent can be sent as data; null for other files
    const char* imageType(const std::string& file) {
        std::string ext = std::filesystem::path(file).extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return std::tolower(c); });
        static const std::pair<const char*, const char*> images[] = {
            {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
            {".gif", "image/gif"}, {".webp", "image/webp"}};
        for (const auto& [suffix, mime] : images) {
            if (ext == suffix) {
                return mime;
            }
        }
        return nullptr;
    }

    std::string base64(const std::string& bytes) {
        static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        for (size_t i = 0; i < bytes.size(); i += 3) {
            const unsigned a = static_cast<unsigned char>(bytes[i]);
            const unsigned b = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
            const unsigned c = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
            out += digits[a >> 2];
            out += digits[((a & 3) << 4) | (b >> 4)];
            out += i + 1 < bytes.size() ? digits[((b & 15) << 2) | (c >> 6)] : '=';
            out += i + 2 < bytes.size() ? digits[c & 63] : '=';
        }
        return out;
    }
} // namespace

Item* Thread::findTool(const std::string& id) {
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if (it->kind == Item::Kind::Tool && it->toolId == id) {
            return &*it;
        }
    }
    return nullptr;
}

bool Thread::starting() const {
    if (link_) {
        return view_.starting;
    }
    return connectOp_.isRunning() || (acp_ && acp_->isRunning() && !acp_->isSessionReady());
}

std::string Thread::startStep() const {
    if (link_) {
        return view_.startStep;
    }
    if (connectOp_.isRunning()) {
        return "Connecting to " + host;
    }
    return acp_ && acp_->isInitialized() ? "Opening the session" : "Starting the agent";
}

bool Thread::busy() const {
    if (link_) {
        return view_.busy;
    }
    return uploadOp_.isRunning() || (connectOp_.isRunning() && !heldPrompt_.empty()) ||
           (acp_ && acp_->isRunning() && (acp_->isTurnActive() || (queued_ && starting())));
}

bool Thread::needsAnswer() const {
    return std::ranges::any_of(items, [](const Item& item) {
        return (item.kind == Item::Kind::Permission || item.kind == Item::Kind::Auth) &&
               (!item.answered || item.terminalSignIn);
    });
}

bool Thread::ensureStarted() {
    if (link_) {
        return false; // the core runs the agent
    }
    if (acp_ && acp_->isRunning()) {
        return true;
    }
    trace::Span ensure("thread.ensure-started", std::format("{} {}", agentId, cut(title, 24)));
    const AcpAgentDef* def = AcpAgents::find(agentId);
    // tests: IMCODE_AGENT_CMD=<binary> stands in for the picked agent (acp-echo-agent)
    const char* testCmd = std::getenv("IMCODE_AGENT_CMD");
    if (testCmd && !*testCmd) {
        testCmd = nullptr;
    }
    std::string error;
    std::string command;                          // remote
    std::optional<std::vector<std::string>> argv; // local
    if (!def && !testCmd) {
        error = "Unknown agent: " + agentId;
    } else if (!host.empty()) {
        AcpAgentDef test;
        test.runCmd = {testCmd ? testCmd : ""};
        command = Remote::agentCommand(testCmd ? test : *def, cwd);
        if (command.empty()) {
            error = def->name + " cannot be started on a remote machine yet.";
        }
    } else {
        {
            trace::Span resolved("agent.resolve", agentId, 0);
            argv = testCmd ? std::vector<std::string>{testCmd} : AcpAgents::resolveInvocation(*def);
            if (argv) {
                resolved.note(argv->front());
            }
        }
        if (!argv && !def->npmPackage.empty() && !bunTried_ && !connectOp_.isRunning()) {
            // npm agents run on bun: none on this machine, so the app's own is fetched once
            bunTried_ = true;
            add({.kind = Item::Kind::Info, .text = "Installing the Bun runtime to run " + def->name + " (once)..."});
            connectOp_.start([] {
                std::string failed;
                AcpRegistry::installBun(failed);
                return failed;
            });
            return false;
        }
        if (!argv && !def->registryId.empty() && !registryTried_ && !connectOp_.isRunning()) {
            // a binary agent (cursor, antigravity) not on PATH: its build from the acp registry, fetched once
            registryTried_ = true;
            add({.kind = Item::Kind::Info, .text = "Downloading " + def->name + " (once)..."});
            connectOp_.start([id = def->registryId] {
                std::string failed;
                const auto all = AcpRegistry::fetch(failed);
                const auto found = std::ranges::find(all, id, &AcpRegistry::Agent::id);
                if (failed.empty() && (found == all.end() || !found->hasBinary)) {
                    failed = "the agent registry has no build of " + id + " for this system";
                }
                if (failed.empty()) {
                    AcpRegistry::installBinary(*found, failed);
                }
                return failed;
            });
            return false;
        }
        if (!argv) {
            error = def->name + " is not installed (it needs bun or its own binary).";
        }
    }
    if (!error.empty()) {
        add({.kind = Item::Kind::Error, .text = error});
        return false;
    }
    // the ssh handshake takes seconds: not on the ui thread. poll() comes back here
    if (!host.empty() && !Ssh::connected(host)) {
        if (!connectOp_.isRunning()) {
            connectOp_.start([host = host] {
                Ssh::Error sshError;
                return Ssh::session(host, "", sshError) ? std::string() : sshError.message;
            });
        }
        return false;
    }
    // a thread nothing was ever sent in has a session the agent never saved: starting it fresh, not resuming ("Resource not found")
    if (!sessionId.empty() && updatedAt == 0 && items.empty() && !acp_) {
        sessionId.clear();
    }
    // one agent per session id on this machine: a second one resuming it would write its transcript too
    if (host.empty() && !sessionId.empty()) {
        std::string owner;
        sessionLock_ = SessionLock::take(sessionId, owner);
        if (!sessionLock_) {
            trace::warn("core.session-owned", std::format("session={} by={}", sessionId.substr(0, 8), owner));
            const std::string say = "This session is already open in another ImCode process (pid " + owner + "): continue it there.";
            if (items.empty() || items.back().text != say) {
                add({.kind = Item::Kind::Info, .text = say});
            }
            return false;
        }
    }
    // the agent replays the conversation it kept: ours would only double it
    replaying_ = !sessionId.empty();
    newSession_ = sessionId.empty();
    if (replaying_ && !keepHistory_) {
        items.clear();
        ++revision_;
    }
    acp_ = std::make_unique<AcpClient>();
    acp_->setHistoryShown(keepHistory_); // the transcript is on screen: no replay wanted
    reconnectWanted_ = false;
    traceStartedAt_ = trace::nowMs();
    trace::Span launch("agent.launch", std::format("{} {} history-shown={}", agentId, sessionId.empty() ? "new" : "resume", keepHistory_));
    // the host is connected by now: opening the channel is one round trip
    const auto [ok, err] =
        host.empty() ? acp_->start(*argv, cwd, mcp.url, mcp.name, mcp.token, sessionId)
                     : acp_->startOver(
                           [host = host, command](auto onStderr, std::string& failed)
                               -> std::unique_ptr<acp::Transport> {
                               Ssh::Error sshError;
                               const auto session = Ssh::session(host, "", sshError);
                               if (!session) {
                                   failed = sshError.message;
                                   return nullptr;
                               }
                               return session->exec(command, std::move(onStderr), failed);
                           },
                           cwd, sessionId);
    if (!ok) {
        add({.kind = Item::Kind::Error, .text = err});
        retireAgent();
    }
    return ok;
}

namespace {
    constexpr size_t kRemoteTail = 512 * 1024; // how much of a remote transcript is read at first
}
namespace {
    long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // a transcript written this recently is in use elsewhere. IMCODE_QUIET_SECONDS: shorter, for checks
    const long long quietSeconds = [] {
        const char* v = std::getenv("IMCODE_QUIET_SECONDS");
        return v ? std::atoll(v) : 120LL;
    }();
}

void Thread::open() {
    if (link_) {
        link_->call(linkId_, "thread.open", {});
        return;
    }
    trace::Span opened("thread.open", std::format("{} session={} items={}", cut(title, 24), sessionId.substr(0, 8), items.size()), 0);
    // a saved thread on this machine is shown from its transcript at once, like the agent's own cli;
    // the agent starts when it is needed (a message, the model picker, a slash command). others (a
    // remote host, an agent without a readable transcript): the agent replays the history
    if (acp_ || watching_ || !items.empty() || sessionId.empty() || tailOp_.isRunning()) {
        return;
    }
    if (host.empty() ? !watch() : tailTried_ || agentId != "claude-code") {
        ensureStarted();
    } else if (!host.empty()) {
        // a remote thread: the end of its transcript is read over ssh and shown at once, then the agent resumes
        // without replaying it (that takes seconds per hundred messages, over the same pipe)
        tailTried_ = true;
        tailAt_ = trace::nowMs();
        tailItems_ = 0;
        // the cache first: what was read last time is on screen in this frame, then brought up to date
        tailHave_ = History::cachedTail(host, agentId, cwd, sessionId);
        tailCached_ = false;
        if (tailHave_.ok) {
            const double from = trace::nowMs();
            showTail(tailHave_.text, tailHave_.text.size() >= kRemoteTail);
            tailCached_ = !items.empty();
            trace::event("thread.tail-cache", std::format("hit age={}s {} bytes {} items parsed in {:.0f} ms", tailHave_.ageSeconds,
                                                         tailHave_.text.size(), items.size(), trace::nowMs() - from));
        } else {
            trace::event("thread.tail-cache", "miss");
        }
        tailOp_.start([host = host, agent = agentId, cwd = cwd, id = sessionId, have = tailHave_] {
            return History::refreshTail(host, agent, cwd, id, have, kRemoteTail);
        });
    }
}

void Thread::showTail(const std::string& text, bool older) {
    const auto entries = History::parse(agentId, text);
    if (entries.empty()) {
        return;
    }
    if (older) {
        add({.kind = Item::Kind::Info, .text = "Earlier messages are not shown."});
    }
    for (const auto& e : entries) {
        add({.kind = e.kind == History::Entry::Kind::User        ? Item::Kind::User
                     : e.kind == History::Entry::Kind::Assistant ? Item::Kind::Assistant
                                                                 : Item::Kind::Tool,
             .text = e.kind == History::Entry::Kind::Tool ? "" : e.text,
             .toolTitle = e.kind == History::Entry::Kind::Tool ? e.text : "",
             .toolStatus = "completed",
             .toolOutput = e.output});
    }
    tailItems_ = items.size();
    keepHistory_ = true; // on screen: the agent resumes the session without replaying it
}

bool Thread::writtenElsewhere() const {
    if (watchPath_.empty() || History::quietFor(watchPath_) >= quietSeconds) {
        return false;
    }
    // written lately by this app's own agent (a run before a restart) is not a terminal's
    const long long wrote = std::time(nullptr) - History::quietFor(watchPath_);
    return !(ownWriteAt > 0 && wrote <= ownWriteAt + 30);
}

void Thread::leaveWatch() {
    if (watching_) {
        trace::event("thread.leave-watch", std::format("{} items={}", cut(title, 24), items.size()));
        watching_ = false;
        keepHistory_ = true;
        ++revision_;
    }
}

bool Thread::watch() {
    trace::Span watched("thread.watch", cut(title, 24));
    // shortcut: this machine only; a remote cli's transcript would be read over sftp
    watchPath_ = host.empty() ? History::transcript(agentId, cwd, sessionId) : "";
    if (watchPath_.empty()) {
        watched.note("no transcript found");
        return false;
    }
    items.clear();
    watchOffset_ = 0;
    // a long conversation: its last few megabytes only (the first line read there is cut, and
    // fails to parse). the rest is in the agent's own history
    std::error_code ec;
    const size_t size = static_cast<size_t>(std::filesystem::file_size(watchPath_, ec));
    const size_t tail = tailBytes_;
    if (!ec && size > tail) {
        watchOffset_ = size - tail;
        // big lines (attachments, request blobs) fill a file with few messages: say so only when some lie before the cut
        bool earlier = true;
        if (watchOffset_ <= 16u << 20) { // shortcut: past 16 MB assume there are some
            std::string head(watchOffset_, '\0');
            std::ifstream in(watchPath_, std::ios::binary);
            in.read(head.data(), static_cast<std::streamsize>(head.size()));
            earlier = head.find("\"type\":\"user\"") != std::string::npos || head.find("\"type\":\"assistant\"") != std::string::npos;
        }
        if (earlier) {
            add({.kind = Item::Kind::Info, .text = "Earlier messages are not shown.", .loadEarlier = true});
        }
    }
    watched.note(std::format("file={} size={} start-at={} read-limit={}", std::filesystem::path(watchPath_).filename().string(), ec ? 0 : size,
                             watchOffset_, tail));
    watchCheckMs_ = 0;
    watching_ = true;
    live_ = writtenElsewhere();
    watched.note(std::format("live-elsewhere={}", live_));
    ++revision_;
    return true;
}

// stopping an agent closes its process or ssh channel and joins its reader: seconds over a slow link
void Thread::retireAgent() {
    if (!acp_) {
        return;
    }
    // shortcut: one detached thread per agent; an exit during the stop leaves the child to the os
    std::thread([old = std::move(acp_), lock = std::move(sessionLock_)]() mutable {
        trace::Span stopped("agent.teardown", "", 50);
        old.reset();
    }).detach();
}

void Thread::release() {
    if (link_) {
        link_->call(linkId_, "thread.release", {});
        return;
    }
    trace::Span released("thread.release", std::format("{} watching={} agent={}", cut(title, 24), watching_, acp_ != nullptr), 5);
    if (watching_) {
        watching_ = false;
        items.clear();
        ++revision_;
        return;
    }
    if (!acp_ || busy() || needsAnswer() || !queue.empty() || connectOp_.isRunning()) {
        return;
    }
    retireAgent();
    items.clear();
    replaying_ = false;
    keepHistory_ = false;
    tailTried_ = false;
    ++revision_;
}

bool Thread::setMcp(Mcp server) {
    const bool same = server.url == mcp.url && server.name == mcp.name && server.token == mcp.token;
    mcp = std::move(server);
    if (same || !acp_) {
        return true;
    }
    if (busy() || needsAnswer() || connectOp_.isRunning()) {
        return false;
    }
    trace::act("agent-restart", "new mcp server");
    retireAgent(); // the transcript stays; the next send starts the agent with the new server and resumes
    return true;
}

void Thread::retryResume() {
    if (link_) {
        link_->call(linkId_, "thread.retryResume", {});
        return;
    }
    trace::act("agent-restart", "retry resume");
    retireAgent();
    replaying_ = false;
    keepHistory_ = false;
    ensureStarted();
}

void Thread::startOver() {
    if (link_) {
        link_->call(linkId_, "thread.startOver", {});
        return;
    }
    trace::act("agent-restart", "start over in a new session");
    retireAgent();
    replaying_ = false;
    keepHistory_ = false;
    sessionId.clear(); // the old one stays the agent's; this thread goes on in a new one
    changed_ = true;
    ensureStarted();
}

void Thread::wake() {
    if (link_) { // asked at most once a second: the record says when the agent is up
        const long long now = static_cast<long long>(trace::nowMs());
        if (!view_.agentOn && !view_.starting && now - wakeAt_ > 1000) {
            wakeAt_ = now;
            link_->call(linkId_, "thread.wake", {});
        }
        return;
    }
    if (watching_ && live_) {
        return; // another client is writing it: no agent of ours beside it
    }
    leaveWatch();
    if (!acp_ && !connectOp_.isRunning()) {
        ensureStarted();
    }
}

void Thread::send(const std::string& text, const std::vector<std::string>& files, const json& extra) {
    if (link_) {
        if (!text.empty() || !files.empty() || !extra.is_null()) {
            json params{{"text", text}, {"files", files}};
            if (!extra.is_null()) {
                params["blocks"] = extra;
            }
            link_->call(linkId_, "thread.send", std::move(params));
        }
        return;
    }
    if ((text.empty() && files.empty() && extra.is_null()) || (watching_ && live_)) { // another client is writing it
        return;
    }
    // quiet there: carry on here, in the same conversation. the transcript stays on screen and the
    // agent's replay of it is dropped
    leaveWatch();
    if (busy()) {
        queue.push_back({text, files, static_cast<long long>(trace::nowMs()), extra}); // a turn is running: this one goes after it
        trace::event("queue.add", std::format("chars={} busy={} turn_active={} queued={}", text.size(), busy(), acp_ && acp_->isTurnActive(), queue.size()));
        ++revision_;
        return;
    }
    queued_ = starting() || !acp_;
    if (wantWorktree && root.empty() && items.empty()) {
        // shortcut: blocks the ui for git (and ssh); with the other blocking starts, move to
        // the host thread
        std::string error;
        const std::string made = Git::addWorktree(host, cwd, Git::slug(text), error);
        if (made.empty()) {
            add({.kind = Item::Kind::Error, .text = error});
            return;
        }
        retireAgent(); // the agent that came up for the pickers is in the project's folder
        sessionId.clear(); // and so is its session: the worktree gets a new one
        root = cwd;
        cwd = made;
        wantWorktree = false;
        add({.kind = Item::Kind::Info, .text = "Working in a new worktree: " + made});
    }
    if (title.empty()) {
        title = text.empty() ? "Attachment" : text.substr(0, text.find('\n'));
    }
    errored = false;
    trace::event("send.request", std::format("phase={} chars={} files={} agent={} starting={} busy={}", uploaded_.snapped ? "after-snapshot" : "first", text.size(), files.size(),
                                      acp_ ? "up" : "none", starting(), busy()));
    traceSentAt_ = trace::nowMs();
    updatedAt = ownWriteAt = std::time(nullptr);
    changed_ = true;
    if (!ensureStarted()) {
        if (connectOp_.isRunning()) {
            heldPrompt_ = text; // sent from poll() once the host answers
            heldFiles_ = files;
            heldExtra_ = extra;
        }
        return;
    }
    // other files go to the host first, off the ui thread; poll() runs this again once they are there
    if (!host.empty()) {
        std::vector<std::string> due;
        for (const auto& file : files) {
            if (!uploaded_.remote.contains(file) && !uploaded_.failed.contains(file)) {
                due.push_back(file);
            }
        }
        // the snapshot of the folder before the turn is a round trip too: it rides along
        if (!due.empty() || !uploaded_.snapped) {
            uploadText_ = text;
            uploadFiles_ = files;
            uploadExtra_ = extra;
            uploadDropped_ = false;
            if (!due.empty()) {
                add({.kind = Item::Kind::Info, .text = "Uploading " + std::to_string(due.size()) + " file(s) to " + host + "..."});
            }
            uploadOp_.start([host = host, cwd = cwd, due, stamp = std::chrono::steady_clock::now().time_since_epoch().count()] {
                Uploaded out;
                out.before = Git::snapshot(host, cwd);
                out.snapped = true;
                Ssh::Error sshError;
                const auto session = Ssh::session(host, "", sshError);
                long long n = 0;
                for (const auto& file : due) {
                    const std::filesystem::path path(file);
                    std::error_code ec;
                    std::string failed;
                    if (std::filesystem::file_size(path, ec) > 20'000'000 || ec) {
                        failed = "over 20 MB";
                    } else if (!session) {
                        failed = sshError.message;
                    } else {
                        std::ifstream in(path, std::ios::binary);
                        const std::string bytes((std::istreambuf_iterator<char>(in)), {});
                        const std::string remote = Remote::uploadPath(path.filename().string(), stamp + n++);
                        if (session->write(remote, bytes, failed)) {
                            out.remote[file] = remote;
                            continue;
                        }
                    }
                    out.failed[file] = failed;
                }
                if (session && !due.empty()) { // old uploads: the folder would only grow
                    std::string ignored;
                    auto lines = session->exec(Remote::cleanUploadsCommand(), nullptr, ignored);
                    for (std::string line; lines && lines->readLine(line);) {
                    }
                }
                return out;
            });
            return;
        }
    }
    // the message's parts: its text, pictures as data, other files as links
    json blocks = json::array({acp::textBlock(text)});
    std::vector<std::string> names;
    for (const auto& file : files) {
        const std::filesystem::path path(file);
        const char* image = imageType(file);
        std::error_code ec;
        if (image && host.empty()) {
            // shortcut: sent whether or not the agent said it reads pictures; one that
            // does not answers with its own error
            if (std::filesystem::file_size(path, ec) > 5'000'000 || ec) {
                add({.kind = Item::Kind::Info, .text = path.filename().string() + " was not attached (over 5 MB)."});
                continue;
            }
            std::ifstream in(path, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), {});
            blocks.push_back({{"type", "image"}, {"mimeType", image}, {"data", base64(bytes)}});
        } else if (host.empty()) {
            blocks.push_back(acp::resourceLinkBlock("file://" + file, path.filename().string()));
        } else if (const auto sent = uploaded_.remote.find(file); sent != uploaded_.remote.end()) {
            // the agent is on the host: the file went there before this call
            blocks.push_back(acp::resourceLinkBlock("file://" + sent->second, path.filename().string()));
        } else {
            const auto why = uploaded_.failed.find(file);
            add({.kind = Item::Kind::Info,
                 .text = path.filename().string() + " was not attached: " +
                         (why == uploaded_.failed.end() ? "not uploaded" : why->second) + "."});
            continue;
        }
        names.push_back(path.filename().string());
    }
    if (extra.is_array()) { // a client's own blocks, as it built them (dearsql: a table's ddl as a resource)
        blocks.insert(blocks.end(), extra.begin(), extra.end());
    }
    if (replaying_) {
        heldUser_ = text;
    } else {
        add({.kind = Item::Kind::User, .text = text, .files = names});
    }
    // the folder as it is now: what the turn changes is measured against it
    if (uploaded_.snapped) {
        turnBefore_ = uploaded_.before;
    } else if (!snapOp_.isRunning()) {
        // shortcut: read while the turn starts, so an edit in its first moments is missed; a turn that
        // ends before it lands gets no changes line
        turnBefore_.clear();
        snapOp_.start([host = host, cwd = cwd] { return Git::snapshot(host, cwd); });
    }
    trace::event("send.dispatch", std::format("chars={} files={} ready={}", text.size(), files.size(), acp_->isSessionReady()));
    acp_->prompt(blocks); // held until the session is ready
}

std::vector<std::pair<std::string, std::string>> dueChoices(const std::vector<acp::ConfigOption>& config,
                                                            std::map<std::string, std::string>& wanted) {
    std::vector<std::pair<std::string, std::string>> due;
    for (const auto& option : config) {
        const auto want = wanted.find(option.id);
        if (want == wanted.end()) {
            continue;
        }
        // a risky mode remembered by an older build is not applied
        const bool offered = std::ranges::any_of(option.options, [&](const auto& o) { return o.value == want->second; }) &&
                             !(option.category == "mode" && riskyMode(want->second));
        if (offered && option.currentValue != want->second) {
            due.emplace_back(*want);
        }
        wanted.erase(want);
    }
    return due;
}

bool riskyMode(std::string text) {
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return std::tolower(c); });
    return std::ranges::any_of(std::initializer_list<const char*>{"bypass", "full", "yolo", "danger"},
                               [&](const char* word) { return text.find(word) != std::string::npos; });
}

void Thread::setConfig(const std::string& id, const std::string& value) {
    const bool modeOption = std::ranges::any_of(config, [&](const auto& o) { return o.id == id && o.category == "mode"; });
    if (!(modeOption && riskyMode(value))) { // this thread only
        picked[id] = value;
        changed_ = true;
    }
    for (auto& option : config) { // the list on screen (cached or not) shows the pick at once
        if (option.id == id && option.type == "select") {
            option.currentValue = value;
        }
    }
    if (link_) {
        link_->call(linkId_, "thread.setOption", {{"id", id}, {"value", value}});
        return;
    }
    if (acp_ && acp_->isSessionReady()) {
        acp_->setConfigOption(id, value);
    } else {
        pending_[id] = value; // the agent drops it before the session: sent with the real options
    }
}

void Thread::cancel(const char* by) {
    if (link_) {
        trace::event("agent.cancel", std::format("by={} via=core", by));
        link_->call(linkId_, "thread.cancel", {});
        return;
    }
    trace::event("agent.cancel", std::format("by={} busy={} queued={}", by, busy(), queue.size()));
    trace::act("cancel", std::format("busy={} queued={}", busy(), queue.size()));
    cancelAtMs_ = trace::nowMs();
    uploadDropped_ = uploadOp_.isRunning(); // the message waits for its files: not sent
    if (acp_) {
        acp_->cancelTurn();
    }
}

void Thread::sendNow(size_t queued) {
    if (link_) {
        link_->call(linkId_, "thread.sendNow", {{"index", queued}});
        return;
    }
    if (queued >= queue.size()) {
        return;
    }
    std::rotate(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(queued),
                queue.begin() + static_cast<std::ptrdiff_t>(queued) + 1);
    if (busy()) {
        const Queued& first = queue.front();
        if (acp_ && acp_->supportsSteering() && !steering_ && first.files.empty() && first.extra.is_null() && acp_->isTurnActive()) {
            // keeps what the interrupted cycle did: better than a stop and a new prompt
            steerPending_ = first;
            steering_ = true;
            queue.erase(queue.begin());
            acp_->steer(json::array({acp::textBlock(steerPending_.text)}));
            ++revision_;
            return;
        }
        trace::event("queue.steer", std::format("mode=now result=unsupported agent={}", acp_ ? "up" : "none"));
        sendNow_ = true; // sent when the stop comes back
        cancel("send-now");
    } else { // left over from a stop: nothing to wait for
        const Queued waiting = queue.front();
        queue.erase(queue.begin());
        send(waiting.text, waiting.files, waiting.extra);
    }
}

void Thread::answerPermission(Item& item, const AcpPermissionOption& option) {
    if (link_) {
        link_->call(linkId_, "permission.answer", {{"index", &item - items.data()}, {"option", option.optionId}, {"prompt", item.permission.rpcId.dump()}});
        item.answered = true;
        item.choice = option.name;
        return;
    }
    if (acp_) {
        acp_->respondPermission(item.permission.rpcId, option.optionId);
    }
    item.answered = true;
    item.choice = option.name;
}

void Thread::signIn(Item& item, const acp::AuthMethod& method) {
    if (link_) {
        link_->call(linkId_, "thread.signIn", {{"index", &item - items.data()}, {"method", method.id}});
        item.answered = true;
        item.choice = method.name;
        return;
    }
    item.answered = true;
    item.choice = method.name;
    if (!acp_) {
        return;
    }
    if (method.type != "terminal") {
        acp_->authenticate(method.id);
        return;
    }
    // the agent's own command plus the method's args, typed into this thread's terminal:
    // the same for a folder here and one over ssh
    const AcpAgentDef* def = AcpAgents::find(agentId);
    const char* testCmd = std::getenv("IMCODE_AGENT_CMD"); // as in ensureStarted
    auto quote = [](const std::string& s) {
        std::string out = "'";
        for (const char c : s) {
            out += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
        return out + "'";
    };
    std::string command;
    for (const auto& [name, value] : method.env) {
        command += name + "=" + quote(value) + " ";
    }
    if (testCmd && *testCmd) {
        command += quote(testCmd);
    } else if (!def) {
        return;
    } else if (!host.empty() && !def->npmPackage.empty()) {
        // as the agent itself starts there (installed under ~/.imcode/agents; `bun x` cannot pick the executable on some hosts).
        // without its leading exec: the shell stays, so the exit code can be read
        command += Remote::agentCommand(*def, cwd, method.args).substr(5);
        terminalCommand = command;
        item.terminalSignIn = true;
        return;
    } else if (!host.empty()) {
        for (const auto& part : def->runCmd) {
            command += quote(part) + " ";
        }
    } else if (const auto argv = AcpAgents::resolveInvocation(*def)) {
        if (const auto bun = AcpRegistry::bunPath(); bun && argv->front() == *bun) {
            for (const auto& [name, value] : AcpRegistry::bunEnv()) {
                command += name + "=" + quote(value) + " ";
            }
        }
        for (const auto& part : *argv) {
            command += quote(part) + " ";
        }
    } else {
        add({.kind = Item::Kind::Error, .text = def->authHint}); // invalidates `item`
        return;
    }
    for (const auto& arg : def && !(testCmd && *testCmd) ? def->runArgs : std::vector<std::string>{}) {
        command += " " + quote(arg);
    }
    for (const auto& arg : method.args) {
        command += " " + quote(arg);
    }
    terminalCommand = command;
    item.terminalSignIn = true;
}

void Thread::continueAfterTerminalSignIn(Item& item) {
    if (link_) {
        item.terminalSignIn = false;
        link_->call(linkId_, "thread.continueSignIn", {{"index", &item - items.data()}});
        return;
    }
    item.terminalSignIn = false;
    signedIn_ = true;
    if (acp_) {
        acp_->retrySession();
    }
}

void Thread::follow() {
    if (std::exchange(earlierWanted_, false) && watching_ && watchOffset_ > 0) {
        tailBytes_ *= 4; // shortcut: reads it all again and the view jumps to the end; prepending would keep the place
        watch();
    }
    // following another client's transcript: what it wrote since, twice a second
    if (watching_ && (nowMs() - watchCheckMs_ > 500 || catchingUp_)) {
        watchCheckMs_ = nowMs();
        const size_t before = watchOffset_;
        trace::Span read("thread.read-transcript", std::filesystem::path(watchPath_).filename().string(), 2);
        size_t entries = 0;
        for (auto& e : History::readFrom(agentId, watchPath_, watchOffset_)) {
            ++entries;
            add({.kind = e.kind == History::Entry::Kind::User        ? Item::Kind::User
                         : e.kind == History::Entry::Kind::Assistant ? Item::Kind::Assistant
                                                                     : Item::Kind::Tool,
                 .text = e.kind == History::Entry::Kind::Tool ? "" : e.text,
                 .toolTitle = e.kind == History::Entry::Kind::Tool ? e.text : "",
                 .toolStatus = "completed",
             .toolOutput = e.output});
        }
        read.note(std::format("entries={} bytes={}", entries, watchOffset_ - before));
        if (items.empty() && !std::exchange(emptyNoted_, true)) {
            add({.kind = Item::Kind::Info, .text = "Nothing to show from the saved history of this conversation. Send a message to continue it."});
        }
        if (entries > 0) {
            read.force();
        }
        const bool live = writtenElsewhere();
        catchingUp_ = watchOffset_ - before >= History::maxRead / 2; // more waiting: read again next poll
        // quiet there: the composer opens; written there again: read only again
        if (live != live_) {
            live_ = live;
            ++revision_;
        }
    }
}

void Thread::noticeElsewhere() {
    if (!acp_ || !acp_->isSessionReady() || watching_ || !host.empty() || busy() || sessionId.empty() ||
        nowMs() - idleCheckMs_ < 1000) {
        return;
    }
    idleCheckMs_ = nowMs();
    const std::string path = History::transcript(agentId, cwd, sessionId);
    std::error_code ec;
    const auto size = path.empty() ? 0 : static_cast<size_t>(std::filesystem::file_size(path, ec));
    if (path.empty() || ec) {
        return;
    }
    // the agent may still write a line or two just after its turn: a few seconds' grace
    if (idleSize_ == 0 || nowMs() - idleSinceMs_ < 5000) {
        idleSize_ = size;
        return;
    }
    if (size > idleSize_) { // written, and not by this app: follow it there, read only
        retireAgent();
        replaying_ = false;
        keepHistory_ = false;
        idleSize_ = 0;
        watch();
    }
}

void Thread::poll() {
    if (link_) {
        return; // the core polls
    }
    snapOp_.check([this](std::string tree) { turnBefore_ = std::move(tree); });
    changesOp_.check([this](std::optional<Item> item) {
        if (item) {
            add(std::move(*item));
        }
    });
    uploadOp_.check([this](Uploaded got) {
        const std::string text = std::exchange(uploadText_, {});
        const auto files = std::exchange(uploadFiles_, {});
        const json extra = std::exchange(uploadExtra_, nullptr);
        if (std::exchange(uploadDropped_, false)) {
            return;
        }
        auto kept = std::move(uploaded_.remote); // copied before the send began: they are not in `got`
        uploaded_ = std::move(got);
        uploaded_.remote.merge(kept);
        send(text, files, extra);
        uploaded_ = {};
    });
    tailOp_.check([this](History::Tail got) {
        const bool alone = !acp_ && items.size() == tailItems_; // nothing was said meanwhile: the tail may change what is shown
        const bool cached = std::exchange(tailCached_, false);
        if (got.ok && alone) {
            if (cached && !got.replaced) {
                if (!got.delta.empty()) {
                    showTail(got.delta, false);
                }
            } else {
                if (cached) {
                    items.clear();
                    ++revision_;
                }
                showTail(got.text, got.text.size() >= kRemoteTail);
            }
        }
        trace::event("thread.tail-refresh", std::format("{} {} ms {} bytes new, {} items", cached ? (got.replaced ? "cache replaced" : "cache + delta") : "no cache",
                                                       static_cast<long>(trace::nowMs() - tailAt_), got.replaced ? got.text.size() : got.delta.size(),
                                                       items.size()));
        ensureStarted();
    });
    connectOp_.check([this](std::string error) {
        const std::string text = std::exchange(heldPrompt_, {});
        const auto files = std::exchange(heldFiles_, {});
        const json extra = std::exchange(heldExtra_, nullptr);
        if (!error.empty()) {
            add({.kind = Item::Kind::Error, .text = error});
        } else if (ensureStarted() && (!text.empty() || !files.empty())) {
            send(text, files, extra);
        }
    });
    if (!acp_) {
        follow();
        return;
    }
    acp_->tick(); // sign-in restarts happen here, on the ui thread
    // its agent appends to the transcript when it loads and when it exits, not only on a prompt:
    // while it runs, any write there is its own. saved every 15 s, so a quit is within the 30 s slack
    {
        const long long now = std::time(nullptr);
        ownWriteAt = now;
        if (now - ownSavedAt_ >= 15) {
            ownSavedAt_ = now;
            changed_ = true;
        }
    }
    bool gone = false;
    bool exited = false; // the agent died: what is on screen stays, and the next start resumes without a replay
    bool followAfter = false;
    bool next = false; // a turn ended: the queue moves on
    const char* nextWhy = "turn-ended";
    auto append = [this](Item::Kind kind, const std::string& text) {
        if (items.empty() || items.back().kind != kind) {
            items.push_back({.kind = kind});
        }
        items.back().text += text;
        ++revision_;
    };
    for (auto& ev : acp_->drainEvents()) {
        if (keepHistory_ && replaying_ &&
            (ev.type == AcpEvent::Type::MessageDelta || ev.type == AcpEvent::Type::UserMessageDelta ||
             ev.type == AcpEvent::Type::ThoughtDelta || ev.type == AcpEvent::Type::ToolCall ||
             ev.type == AcpEvent::Type::ToolCallUpdate || ev.type == AcpEvent::Type::Plan)) {
            continue; // the history is on screen already, from the transcript
        }
        if (trace::enabled()) {
            const double now = trace::nowMs();
            switch (ev.type) {
            case AcpEvent::Type::SessionReady:
                trace::event("agent.session-ready", std::format("{:.0f} ms after launch, items={}", now - traceStartedAt_, items.size()));
                break;
            case AcpEvent::Type::MessageDelta:
            case AcpEvent::Type::ThoughtDelta:
            case AcpEvent::Type::ToolCall:
                if (traceSentAt_ > 0) {
                    trace::event("turn.first-output", std::format("{:.0f} ms after send", now - traceSentAt_));
                    traceSentAt_ = 0;
                }
                break;
            case AcpEvent::Type::TurnEnded:
                trace::event("turn.ended", std::format("{} items={}", ev.text, items.size()));
                break;
            case AcpEvent::Type::Error:
                trace::warn("agent.error", cut(ev.text, 200));
                break;
            case AcpEvent::Type::Exited:
                trace::warn("agent.exited", cut(ev.text, 200));
                break;
            case AcpEvent::Type::ResumeFailed:
                trace::warn("agent.resume-failed", cut(ev.text, 200));
                break;
            case AcpEvent::Type::Permission:
                trace::event("agent.permission", ev.permission.title);
                break;
            default:
                break;
            }
        }
        switch (ev.type) {
        case AcpEvent::Type::SessionReady:
            idleSize_ = 0; // measured again once it has been idle a moment
            idleSinceMs_ = nowMs();
            replaying_ = false;
            keepHistory_ = false;
            queued_ = false;
            if (const std::string id = acp_->sessionId(); id != sessionId) {
                sessionId = id;
                changed_ = true;
            }
            acp_->listSessions();
            if (std::exchange(signedIn_, false) && heldUser_.empty()) {
                // the message that met the expired login is asked again, not shown twice
                // shortcut: its text only; attachments are not resent
                const auto last = std::ranges::find_if(items.rbegin(), items.rend(), [](const Item& i) {
                    return i.kind != Item::Kind::Error && i.kind != Item::Kind::Info && i.kind != Item::Kind::Auth;
                });
                if (last != items.rend() && last->kind == Item::Kind::User) {
                    acp_->prompt(json::array({acp::textBlock(last->text)}));
                } else {
                    add({.kind = Item::Kind::Info, .text = "Signed in."});
                    next = true; // nothing to ask again: what was queued goes now
                }
            }
            if (!heldUser_.empty()) {
                add({.kind = Item::Kind::User, .text = std::exchange(heldUser_, {})});
            }
            // a resume after a lost connection starts no turn, so nothing would end and flush what waited
            if (!queue.empty() && heldPrompt_.empty() && !next) {
                next = true;
                nextWhy = "session-ready";
            }
            break;
        case AcpEvent::Type::MessageDelta:
            append(Item::Kind::Assistant, ev.text);
            break;
        case AcpEvent::Type::UserMessageDelta:
            append(Item::Kind::User, ev.text);
            break;
        case AcpEvent::Type::ThoughtDelta:
            append(Item::Kind::Thought, ev.text);
            break;
        case AcpEvent::Type::ToolCall:
        case AcpEvent::Type::ToolCallUpdate: {
            Item* item = findTool(ev.tool.id);
            if (!item) {
                add({.kind = Item::Kind::Tool, .toolId = ev.tool.id});
                item = &items.back();
            }
            if (!ev.tool.title.empty()) {
                item->toolTitle = ev.tool.title;
            }
            if (!ev.tool.status.empty()) {
                item->toolStatus = ev.tool.status;
            }
            if (ev.tool.replaceOutput) {
                item->toolOutput = ev.tool.output;
            } else {
                item->toolOutput += ev.tool.output;
            }
            if (!ev.tool.paths.empty()) {
                const std::string path = underProject(ev.tool.paths.front());
                item->toolPath = path.starts_with("/") ? "" : path; // the viewer shows the project
            }
            if (!ev.tool.diffs.empty()) { // each update carries the edits as they stand
                item->changes.clear();
                for (const auto& diff : ev.tool.diffs) {
                    Item::Change change{diff.path, Diff::lines(diff.oldText, diff.newText), 0, 0};
                    change.path = underProject(change.path);
                    for (const auto& line : change.lines) {
                        change.added += line.kind == '+';
                        change.removed += line.kind == '-';
                    }
                    item->changes.push_back(std::move(change));
                }
            }
            ++revision_;
            break;
        }
        case AcpEvent::Type::Plan: {
            auto it = std::ranges::find_if(items.rbegin(), items.rend(), [](const Item& item) {
                return item.kind == Item::Kind::Plan;
            });
            if (it == items.rend()) {
                add({.kind = Item::Kind::Plan});
                it = items.rbegin();
            }
            it->plan = std::move(ev.plan);
            ++revision_;
            break;
        }
        case AcpEvent::Type::Permission: {
            Item item{.kind = Item::Kind::Permission};
            item.permission = std::move(ev.permission);
            add(std::move(item));
            break;
        }
        case AcpEvent::Type::AuthRequired: {
            Item item{.kind = Item::Kind::Auth};
            item.authMethods = std::move(ev.authMethods);
            add(std::move(item));
            break;
        }
        case AcpEvent::Type::TurnEnded:
            idleSize_ = 0;
            idleSinceMs_ = nowMs();
            unread = true;
            updatedAt = ownWriteAt = std::time(nullptr);
            changed_ = true;
            // a stop keeps the queue for the user to decide, unless it was made for "send now"
            next = ev.text != "cancelled" || sendNow_;
            sendNow_ = false;
            if (ev.text != "end_turn" && ev.text != "cancelled" && !ev.text.empty()) {
                add({.kind = Item::Kind::Info, .text = "Turn stopped: " + ev.text});
                errored = true;
            }
            // what the turn changed in the folder, as a line under it
            if (!turnBefore_.empty()) {
                const std::string before = std::exchange(turnBefore_, {});
                if (!changesOp_.isRunning()) {
                    // off the ui thread (a big folder takes a second): one at a time, and the line lands
                    // when it is measured, after anything sent meanwhile; a turn ending first gets no line
                    changesOp_.start([host = host, cwd = cwd, before] { return turnChanges(host, cwd, before); });
                }
            }
            break;
        case AcpEvent::Type::Info:
            add({.kind = Item::Kind::Info, .text = ev.text});
            break;
        case AcpEvent::Type::ResumeFailed: {
            const bool inUse = ev.reason == "thread_active_writer" || ev.text.find("active writer") != std::string::npos;
            add({.kind = Item::Kind::Error,
                 .text = inUse ? "This conversation is open in another client (a terminal or another app). Close it "
                                 "there, then try again.\n\n" + ev.text
                               : "Could not resume this conversation: " + ev.text,
                 .resumeChoice = true});
            gone = true; // the agent is stopped: nothing runs until the user picks
            errored = true;
            if (inUse) {
                followAfter = true; // shown live from its transcript meanwhile
            }
            break;
        }
        case AcpEvent::Type::Error: {
            std::string text = ev.text;
            if (const AcpAgentDef* def = AcpAgents::find(agentId);
                def && text.find("uth") != std::string::npos) {
                text += "\n" + def->authHint;
            }
            add({.kind = Item::Kind::Error, .text = std::move(text)});
            errored = true;
            break;
        }
        case AcpEvent::Type::Exited: {
            // the agent's startup timing and debug lines ride in its stderr: they are not errors
            std::vector<std::string> real;
            for (size_t from = 0; from < ev.text.size();) {
                const size_t to = std::min(ev.text.find('\n', from), ev.text.size());
                const std::string line = ev.text.substr(from, to - from);
                from = to + 1;
                if (!line.empty() && !line.starts_with("[session/") && line.find("durationMs=") == std::string::npos) {
                    real.push_back(line);
                }
            }
            const bool cancelled = cancelAtMs_ > 0 && trace::nowMs() - cancelAtMs_ < 10000;
            const bool lost = !host.empty() && !Ssh::connected(host);
            const char* reason = cancelled ? "cancel" : lost ? "disconnect" : "crash";
            trace::warn("agent.exit", std::format("reason={} host={} code=n/a real_lines={}", reason, host.empty() ? "local" : host, real.size()));
            bool authLine = false;
            std::string text, details;
            for (size_t i = 0; i < real.size(); ++i) {
                authLine = authLine || real[i].find("uth") != std::string::npos;
                if (i < 2) {
                    text += (text.empty() ? "" : "\n") + real[i];
                }
                details += (details.empty() ? "" : "\n") + real[i];
            }
            if (!cancelled && !lost && !real.empty()) { // a real crash: a short card, the rest behind a toggle
                if (const AcpAgentDef* def = AcpAgents::find(agentId); def && authLine) {
                    text += "\n" + def->authHint;
                }
                errored = true;
                add({.kind = Item::Kind::Error, .text = std::move(text), .details = real.size() > 2 ? std::move(details) : ""});
            }
            add({.kind = Item::Kind::Info,
                 .text = cancelled ? "Stopped. The next message restarts it."
                         : lost    ? "Disconnected. The next message reconnects."
                                   : "Agent exited. The next message restarts it."});
            reconnectWanted_ = lost && !cancelled; // the link came back: the agent starts again by itself (Thread::wantsReconnect)
            gone = true;
            exited = true;
            break;
        }
        case AcpEvent::Type::Usage:
            contextUsed = ev.used;
            contextSize = ev.size;
            cost = ev.cost >= 0 ? ev.cost : cost;
            break;
        case AcpEvent::Type::Title: // the agent's summary reads better than the first prompt
            if (!renamed) {
                title = cut(ev.text, 80);
                changed_ = true;
            }
            break;
        case AcpEvent::Type::Sessions:
            found = std::move(ev.sessions);
            break;
        case AcpEvent::Type::ConfigOptions:
            config = std::move(ev.configOptions);
            for (const auto& [id, value] : dueChoices(config, wanted)) {
                acp_->setConfigOption(id, value);
            }
            // picks made here meanwhile win over the remembered ones
            for (const auto& [id, value] : std::exchange(pending_, {})) {
                const bool due = std::ranges::any_of(config, [&, &id = id, &value = value](const auto& option) {
                    return option.id == id && option.currentValue != value &&
                           std::ranges::any_of(option.options, [&](const auto& o) { return o.value == value; });
                });
                if (due) {
                    acp_->setConfigOption(id, value);
                }
            }
            if (!config.empty()) { // an agent with no options does not wipe what it offered before
                optionCache()[host + "|" + agentId] = config;
                changed_ = true; // saved with the list: the next new thread starts from it
            }
            break;
        case AcpEvent::Type::SteerResult: {
            const Queued steered = std::exchange(steerPending_, {});
            const bool was = std::exchange(steering_, false);
            trace::event("queue.steer", std::format("mode=now result={} {}", ev.text == "injected" ? "ok" : ev.text == "promptRequired" ? "idle" : ev.text == "unsupported" ? "unsupported" : "error", cut(ev.reason, 120)));
            if (!was) {
                break;
            }
            if (ev.text == "injected") {
                add({.kind = Item::Kind::User, .text = steered.text}); // where it went in: between the steps
                errored = false;
            } else if (ev.text == "promptRequired") {
                queue.insert(queue.begin(), steered); // no turn was running: an ordinary send
                next = true;
            } else {
                add({.kind = Item::Kind::Info, .text = "The agent could not take it mid-turn: stopping the turn instead."});
                queue.insert(queue.begin(), steered);
                sendNow_ = true;
                cancel("send-now");
            }
            break;
        }
        case AcpEvent::Type::Commands:
            commands = std::move(ev.commands);
            break;
        }
    }
    flushPending_ = (flushPending_ || next) && !queue.empty();
    if (next && flushPending_ && (gone || busy())) { // why a queued message did not go now
        trace::event("queue.hold", std::format("reason={} queued={}", gone ? "agent-gone" : "busy", queue.size()));
    }
    if (flushPending_ && !gone && !queue.empty() && !busy()) {
        flushPending_ = false;
        const Queued waiting = queue.front();
        queue.erase(queue.begin());
        trace::event("queue.flush", std::format("reason={} waited_ms={:.0f} left={}", nextWhy, waiting.at ? trace::nowMs() - static_cast<double>(waiting.at) : 0.0, queue.size()));
        send(waiting.text, waiting.files, waiting.extra);
        AcpHost::wake(); // a frame now: the next turn does not wait for an input event
    }
    if (gone) {
        flushPending_ = false;
        retireAgent();
        replaying_ = false;
        keepHistory_ = exited && !sessionId.empty() && !items.empty(); // resumed later without replaying 400 messages
        queued_ = false;
        heldUser_.clear();
    }
    if (followAfter) {
        std::vector<Item> kept = std::move(items); // the error and its buttons stay on top
        if (watch()) {
            items = std::move(kept);
        }
    }
    follow();
    noticeElsewhere();
}

void Thread::applyRecord(const nlohmann::json& r) {
    auto take = [&](const char* key, auto& to) {
        if (r.contains(key)) {
            to = r[key].get<std::remove_reference_t<decltype(to)>>();
        }
    };
    take("title", title);
    take("renamed", renamed);
    take("archived", archived);
    take("pinned", pinnedAt);
    take("cwd", cwd);
    take("root", root);
    take("session", sessionId);
    take("updated", updatedAt);
    take("errored", errored);
    take("worktree", wantWorktree);
    take("contextUsed", contextUsed);
    take("contextSize", contextSize);
    take("cost", cost);
    take("unread", unread);
    if (r.contains("queue")) {
        queue.clear();
        for (const auto& q : r["queue"]) {
            queue.push_back({q.get<std::string>(), {}});
        }
    }
    if (r.contains("config")) {
        config = acp::configOptionsFromJson(r["config"]);
    }
    if (r.contains("commands")) {
        commands.clear();
        for (const auto& c : r["commands"]) {
            commands.push_back({c.value("name", ""), c.value("description", ""), c.value("hint", "")});
        }
    }
    if (r.contains("terminalCommand") && !r["terminalCommand"].get<std::string>().empty()) {
        terminalCommand = r["terminalCommand"].get<std::string>();
    }
    take("busy", view_.busy);
    take("starting", view_.starting);
    take("replaying", view_.replaying);
    take("agentOn", view_.agentOn);
    take("following", view_.following);
    take("watching", view_.watching);
    take("newSession", view_.newSession);
    take("reconnecting", view_.reconnecting);
    take("loadingHistory", view_.loadingHistory);
    take("startStep", view_.startStep);
}

void Thread::applyItems(size_t from, std::vector<Item> list) {
    items.resize(std::min(from, items.size()));
    for (auto& item : list) {
        items.push_back(std::move(item));
    }
    ++revision_;
}

void Thread::rename(const std::string& to) {
    title = to;
    renamed = true;
    changed_ = true;
    if (link_) {
        link_->call(linkId_, "thread.rename", {{"title", to}});
    }
}

void Thread::setPinned(bool on) {
    pinnedAt = on ? static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) : 0;
    changed_ = true;
    if (link_) {
        link_->call(linkId_, "thread.pin", {{"pinned", on}});
    }
}

void Thread::setArchived(bool on) {
    archived = on;
    if (on) {
        pinnedAt = 0; // archiving unpins
    }
    changed_ = true;
    if (link_) {
        link_->call(linkId_, "thread.archive", {{"archived", on}});
    }
}

void Thread::markRead() {
    if (unread) {
        unread = false;
        if (link_) {
            link_->call(linkId_, "thread.read", {});
        }
    }
}

void Thread::dropQueued(size_t index) {
    if (index < queue.size()) {
        queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(index));
        if (link_) {
            link_->call(linkId_, "thread.dropQueued", {{"index", index}});
        }
    }
}

void Thread::setWorktree(bool on) {
    wantWorktree = on;
    if (link_) {
        link_->call(linkId_, "thread.setWorktree", {{"value", on}});
    }
}

void Thread::requestRemove() {
    if (link_) {
        link_->call(linkId_, "thread.remove", {});
    }
}

bool Thread::wantsReconnect() const {
    return !link_ && reconnectWanted_ && !acp_ && !host.empty() && Ssh::connected(host);
}

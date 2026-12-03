#include "acp_host/client.hpp"
#include "acp_host/agents.hpp"
#include "acp_host/registry.hpp"
#include "acp_host/host.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include "acp_host/host.hpp"
#include <chrono>
#include <utility>

namespace {
    double msSince(std::chrono::steady_clock::time_point since) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
    }

    acp::Protocol protocolFromEnv() {
        const char* v = std::getenv("IMCODE_ACP_PROTOCOL");
        const std::string s = v ? v : "";
        return s == "auto" ? acp::Protocol::Auto : s == "v2" ? acp::Protocol::V2 : acp::Protocol::V1;
    }

    // AcpEvent carries the v1 shapes: v2 values are mapped onto them
    acp::AuthMethod authFromV2(const acp::v2::AuthMethod& m) {
        acp::AuthMethod out{m.methodId, m.name, m.description, m.type == "agent" ? "" : m.type, m.args, {}, m.meta};
        for (const auto& e : m.env) {
            out.env.emplace_back(e.name, e.value);
        }
        return out;
    }

    // configId/groupId were id/group in v1; the rest of the shape is the same
    nlohmann::json v1Names(nlohmann::json j) {
        if (j.is_array()) {
            for (auto& e : j) {
                e = v1Names(std::move(e));
            }
        } else if (j.is_object()) {
            nlohmann::json out = nlohmann::json::object();
            for (auto& [k, v] : j.items()) {
                out[k == "configId" ? "id" : k == "groupId" ? "group" : k] = v1Names(v);
            }
            return out;
        }
        return j;
    }
    std::vector<acp::ConfigOption> configFromV2(const nlohmann::json& result) {
        return acp::configOptionsFromJson(v1Names(result.is_object() ? result.value("configOptions", nlohmann::json::array()) : result));
    }

    // a tool call's text as it stands after an update: a command's output in _meta (terminal_output
    // whole, terminal_output_delta added to what came before; agents use them for a client on v2 or
    // with the terminal extension), else the content, else rawOutput when it is text
    std::string toolText(const nlohmann::json& meta, std::string contentText,
                         const nlohmann::json& rawOutput, const std::string& before) {
        if (meta.is_object()) {
            if (const auto it = meta.find("terminal_output"); it != meta.end() && it->is_string()) {
                return it->get<std::string>();
            }
            if (const auto it = meta.find("terminal_output_delta"); it != meta.end() && it->is_string()) {
                return before + it->get<std::string>();
            }
        }
        if (contentText.ends_with('\n')) {
            contentText.pop_back(); // its item separator: a growing item must still extend what was sent
        }
        if (!contentText.empty()) {
            return contentText;
        }
        if (rawOutput.is_string()) {
            return rawOutput.get<std::string>();
        }
        std::string text;
        for (const auto& block : rawOutput.is_array() ? rawOutput : nlohmann::json::array()) {
            text += acp::contentBlockText(block);
        }
        // shortcut: no text at all leaves the output as it was (a bare terminal item must not wipe
        // it), so an agent that empties a call's content on purpose still shows the old text
        return text.empty() ? before : text;
    }
    // what the event carries for a call whose text is now `text`: the new end when it extends what was
    // sent, else the whole text, replacing it (an update's content replaces the earlier content)
    void setToolText(AcpToolCall& tool, std::string& sent, std::string text) {
        if (text.starts_with(sent)) {
            tool.output = text.substr(sent.size());
        } else {
            tool.output = text;
            tool.replaceOutput = true;
        }
        sent = std::move(text);
    }

    // terminal_output_chunk data. \r dropped: agents run commands on a pty (CRLF)
    std::string fromBase64(const std::string& in) {
        static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        int bits = 0, value = 0;
        for (const char c : in) {
            const size_t i = chars.find(c);
            if (i == std::string::npos) {
                continue; // padding, line breaks
            }
            value = (value << 6) | static_cast<int>(i);
            if ((bits += 6) >= 8) {
                bits -= 8;
                if (const char b = static_cast<char>((value >> bits) & 0xff); b != '\r') {
                    out += b;
                }
            }
        }
        return out;
    }

    // a v2 diff has no old and new text, only changes[] and maybe a git patch. thread.cpp
    // diffs old against new, so each file's hunks become an old text (context and -) and a
    // new text (context and +): the same +/- lines come out.
    // shortcut: line numbers and the gaps between hunks are lost; read the patch's @@ lines
    // if the viewer ever shows numbers
    std::vector<AcpToolCall::Diff> diffsFromV2(const nlohmann::json& item) {
        std::vector<std::string> paths;
        for (const auto& c : item.value("changes", nlohmann::json::array())) {
            if (c.is_object() && c.contains("path") && c["path"].is_string()) {
                paths.push_back(c["path"].get<std::string>());
            }
        }
        const auto patch = item.find("patch");
        std::vector<AcpToolCall::Diff> out;
        if (patch == item.end() || !patch->is_object() || !patch->contains("text") || !(*patch)["text"].is_string()) {
            for (const auto& p : paths) {
                out.push_back({p, "", ""});
            }
            return out;
        }
        // the patch names files relative to the repo (b/src/x.cpp): map each to its absolute change path
        const auto absolute = [&](std::string rel) {
            if (rel.starts_with("a/") || rel.starts_with("b/")) {
                rel = rel.substr(2);
            }
            for (const auto& p : paths) {
                if (p == rel || p.ends_with("/" + rel)) {
                    return p;
                }
            }
            return paths.size() == 1 ? paths.front() : rel;
        };
        const std::string text = (*patch)["text"].get<std::string>();
        AcpToolCall::Diff* cur = nullptr;
        // a hunk is counted from its @@ -a,b +c,d @@ header: inside it, a removed "-- x" line reads
        // "--- x" and must not pass for the next file's header
        long oldLeft = 0, newLeft = 0;
        bool hunks = false; // the current file has had one: a "--- " now is the next file
        const auto count = [](const std::string& line, char sign) {
            const size_t at = line.find(sign, 2);
            if (at == std::string::npos) {
                return 0L;
            }
            const size_t comma = line.find(',', at), space = line.find(' ', at);
            return comma != std::string::npos && comma < space ? std::atol(line.c_str() + comma + 1) : 1L;
        };
        for (size_t pos = 0; pos < text.size();) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) {
                end = text.size();
            }
            const std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            if ((oldLeft > 0 || newLeft > 0) && line.starts_with("\\")) {
                continue; // \ No newline at end of file
            }
            if ((oldLeft > 0 || newLeft > 0) && (line.empty() || line[0] == ' ' || line[0] == '-' || line[0] == '+')) {
                const char sign = line.empty() ? ' ' : line[0]; // blank: a context line that lost its space
                const std::string body = (line.empty() ? "" : line.substr(1)) + "\n";
                if (sign != '+') {
                    cur->oldText += body;
                    --oldLeft;
                }
                if (sign != '-') {
                    cur->newText += body;
                    --newLeft;
                }
                continue;
            }
            oldLeft = newLeft = 0; // a short hunk: this line is a header again
            if (line.starts_with("diff --git ") || (line.starts_with("--- ") && (!cur || hunks))) {
                out.push_back({"", "", ""}); // a new file (a bare unified diff has no diff --git line)
                cur = &out.back();
                hunks = false;
            }
            if (cur && (line.starts_with("--- ") || line.starts_with("+++ "))) {
                // +++ comes second, so the new name wins (a move); /dev/null is an add or delete
                if (const std::string name = line.substr(4); name != "/dev/null") {
                    cur->path = absolute(name);
                }
            } else if (cur && line.starts_with("@@ ")) {
                oldLeft = count(line, '-');
                newLeft = count(line, '+');
                hunks = true;
            }
        }
        std::erase_if(out, [](const AcpToolCall::Diff& d) { return d.path.empty(); });
        return out;
    }
    // passes lines through and reports each one: the log view of what crossed the wire
    class TracedTransport : public acp::Transport {
    public:
        TracedTransport(std::unique_ptr<acp::Transport> inner, std::function<void(char, const std::string&)> trace)
            : inner_(std::move(inner)), trace_(std::move(trace)) {}
        bool readLine(std::string& line) override {
            const bool ok = inner_->readLine(line);
            if (ok) {
                trace_('<', line);
            }
            return ok;
        }
        bool writeLine(const std::string& line) override {
            trace_('>', line);
            return inner_->writeLine(line);
        }
        void close() override {
            inner_->close();
        }
        [[nodiscard]] bool isOpen() const override {
            return inner_->isOpen();
        }

    private:
        std::unique_ptr<acp::Transport> inner_;
        std::function<void(char, const std::string&)> trace_;
    };
} // namespace

using json = nlohmann::json;

AcpClient::~AcpClient() {
    stop();
}

std::pair<bool, std::string>
AcpClient::start(const std::vector<std::string>& argv, const std::string& cwd,
                 const std::string& mcpUrl, const std::string& mcpName, const std::string& mcpToken,
                 const std::string& resumeSessionId,
                 const std::vector<std::pair<std::string, std::string>>& extraEnv,
                 const std::string& preferredAuthMethod) {
    if (conn_ && conn_->isRunning()) {
        return {true, ""};
    }
    launchedAt_ = std::chrono::steady_clock::now();
    cwd_ = cwd;
    mcpUrl_ = mcpUrl;
    mcpName_ = mcpName;
    mcpToken_ = mcpToken;
    resumeSessionId_ = resumeSessionId;

    acp::SpawnOptions opts;
    // an agent started over ssh works in a folder that is not on this machine
    if (std::error_code ec; std::filesystem::is_directory(cwd, ec)) {
        opts.cwd = cwd;
    }
    // GUI apps on macOS get a minimal PATH; use the login shell's so agents
    // installed via npm/homebrew are found
    AcpHost::logf(acp::LogLevel::Info, "ACP: launching {} (argv {})", argv.empty() ? "(remote)" : argv.front(), argv.size());
    if (const std::string& path = AcpAgents::loginShellPath(); !path.empty()) {
        opts.env.emplace_back("PATH", path);
    }
    AcpHost::logf(acp::LogLevel::Info, "ACP: login shell path ready {:.0f} ms after launch", msSince(launchedAt_));
    // claude refuses to start when it thinks it is nested in another session;
    // inherited when the host app itself was launched from one
    opts.dropEnv = {"CLAUDECODE", "CLAUDE_CODE_ENTRYPOINT",
                    // the agent runs where the window is: started from an ssh shell, gemini
                    // would think it is remote and print a sign-in url into the protocol
                    "SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY"};
    // the managed bun keeps its package cache next to itself, not in ~/.bun; the
    // user's own bun keeps theirs
    if (const auto bun = AcpRegistry::bunPath(); bun && !argv.empty() && argv.front() == *bun) {
        for (const auto& kv : AcpRegistry::bunEnv())
            opts.env.push_back(kv);
    }
    // api keys saved in AI Settings; a key already in the environment wins
    exportedApiKey_ = false;
    for (const auto& [name, value] : extraEnv) {
        if (!value.empty() && !std::getenv(name.c_str())) {
            opts.env.emplace_back(name, value);
            exportedApiKey_ = true;
        }
    }
    authTried_ = false;
    preferredAuth_ = preferredAuthMethod;
    sessionRequested_ = false;
    initialized_ = false;
    startParams_ = {argv, cwd, mcpUrl, mcpName, mcpToken, extraEnv};
    // v1 stays exactly what it was: the same connection and the same initialize
    protocol_ = forceV1_ ? acp::Protocol::V1 : protocolFromEnv();
    v2_ = false;
    const auto connect = [this](std::unique_ptr<acp::Transport> t) {
        conn_ = protocol_ == acp::Protocol::V1
                    ? std::make_unique<acp::Connection>(*this, traced(std::move(t)))
                    : std::make_unique<acp::Connection>(static_cast<acp::Client&>(*this), static_cast<acp::v2::Client&>(*this), traced(std::move(t)));
    };

    if (open_) {
        std::string err;
        auto transport = open_([this](const std::string& line) { agentStderr(line); }, err);
        if (!transport) {
            return {false, err};
        }
        connect(std::move(transport));
    } else {
        if (!opts.onStderr) {
            opts.onStderr = [this](const std::string& line) { agentStderr(line); };
        }
        auto [process, err] = acp::ProcessTransport::spawn(argv, opts);
        if (!process) {
            return {false, err};
        }
        connect(std::move(process));
    }
    AcpHost::logf(acp::LogLevel::Info, "ACP: transport up {:.0f} ms after launch, sending initialize", msSince(launchedAt_));
    // no fs and no terminal (acp v2 drops both). terminal sign-in
    // yes: claude offers no method without it (the panel opens the system terminal)
    acp::ClientCapabilities caps;
    caps.authTerminal = true;
    if (protocol_ == acp::Protocol::V1) {
        conn_->initialize(caps, acp::kProtocolVersion, [this](acp::Response r) { onInitialized(r); });
    } else {
        // auto: offer v2, a v1 agent gets a v1 initialize with these caps (terminal sign-in kept)
        acp::Handshake hs{.protocol = protocol_, .info = {"imcode", "", "0.1.0", {}}, .capabilities = caps};
        conn_->handshake(hs, [this](acp::Response r) { onInitialized(r); });
    }
    return {true, ""};
}

std::pair<bool, std::string> AcpClient::startOver(OpenTransport open, const std::string& cwd,
                                                  const std::string& resumeSessionId) {
    open_ = std::move(open);
    return start({}, cwd, "", "", "", resumeSessionId);
}

void AcpClient::onInitialized(const acp::Response& r) {
    AcpHost::logf(acp::LogLevel::Info, "ACP: initialize answered {:.0f} ms after launch (ok={})", msSince(launchedAt_), r.ok());
    initialized_ = true;
    if (!r.ok()) {
        if (r.error->code == acp::v2::ErrorCode::ReconnectWithV1) {
            // a v1 agent that will not take a second initialize: start over on v1. this is the
            // reader thread, which stop() joins, so tick() does it
            AcpHost::logf(acp::LogLevel::Info, "ACP: agent refused the v1 re-initialize, restarting on v1");
            restartV1_ = true;
            AcpHost::wake();
            return;
        }
        pushEvent({.type = AcpEvent::Type::Error, .text = r.error->describe()});
        return;
    }
    v2_ = conn_->protocolVersion() == 2;
    bool mcpHttp = false;
    if (v2_) {
        const auto init = acp::v2::InitializeResponse::fromJson(r.result);
        loadSession_ = resumeSession_ = listSessions_ = init.capabilities.session; // baseline in v2
        // shortcut: v2 steers with a plain session/prompt during a turn (steering vs queueing is up to
        // the agent); not wired, so steer() answers unsupported on v2 and the app stops the turn instead
        steering_ = false;
        authMethods_.clear();
        for (const auto& m : init.authMethods) {
            authMethods_.push_back(authFromV2(m));
        }
        mcpHttp = init.capabilities.mcpHttp;
    } else {
        const auto init = acp::InitializeResult::fromJson(r.result);
        loadSession_ = init.agentCapabilities.loadSession;
        steering_ = init.meta.is_object() && init.meta.value("steering", nlohmann::json::object()).value("supported", false);
        resumeSession_ = init.agentCapabilities.sessionResume;
        listSessions_ = init.agentCapabilities.sessionList;
        authMethods_ = init.authMethods;
        mcpHttp = init.agentCapabilities.mcpHttp;
    }
    AcpHost::logf(acp::LogLevel::Info, "ACP: protocol v{}", v2_ ? 2 : 1);

    mcpServers_ = json::array();
    if (!mcpUrl_.empty() && mcpHttp) {
        std::vector<std::pair<std::string, std::string>> headers;
        if (!mcpToken_.empty()) {
            headers.emplace_back("Authorization", "Bearer " + mcpToken_);
        }
        if (v2_) {
            mcpServers_.push_back(acp::v2::McpServerHttp{mcpName_, mcpUrl_, headers, {}}.toJson());
        } else {
            acp::McpServerHttp server;
            server.name = mcpName_;
            server.url = mcpUrl_;
            server.headers = headers;
            mcpServers_.push_back(server.toJson());
        }
    }
    if (authFirst_ && !preferredAuth_.empty()) {
        authFirst_ = false;
        authTried_ = true;
        authenticateWith(preferredAuth_); // opens the session once it succeeds
        return;
    }
    openSession();
}

void AcpClient::retrySession() {
    if (conn_ && conn_->isRunning() && !sessionReady_)
        openSession();
}

void AcpClient::openSession() {
    sessionAskedAt_ = std::chrono::steady_clock::now();
    sessionRequested_ = true;
    if (v2_) {
        // session/load is gone: session/resume replays from the start when asked, ending at replay_complete
        if (!resumeSessionId_.empty()) {
            acp::v2::ResumeSessionRequest req;
            req.sessionId = resumeSessionId_;
            req.cwd = cwd_;
            req.mcpServers = mcpServers_;
            const bool replay = !historyShown_;
            if (replay) {
                req.replayFrom = acp::v2::replayFromStart();
            }
            replayPending_ = replay;
            readyAfterReplay_ = false;
            conn_->resumeSession(req, [this, replay](acp::Response res) {
                onSessionOpened(replay ? "session/load" : "session/resume", res);
            });
            return;
        }
        acp::v2::NewSessionRequest req;
        req.cwd = cwd_;
        req.mcpServers = mcpServers_;
        conn_->newSession(req, [this](acp::Response res) { onSessionOpened("session/new", res); });
        return;
    }
    if (!resumeSessionId_.empty() && historyShown_ && resumeSession_) {
        acp::ResumeSessionRequest req;
        req.sessionId = resumeSessionId_;
        req.cwd = cwd_;
        req.mcpServers = mcpServers_;
        conn_->resumeSession(req, [this](acp::Response res) { onSessionOpened("session/resume", res); });
        return;
    }
    if (!resumeSessionId_.empty() && loadSession_) {
        conn_->loadSession(resumeSessionId_, cwd_, mcpServers_,
                           [this](acp::Response res) { onSessionOpened("session/load", res); });
        return;
    }
    if (!resumeSessionId_.empty()) {
        pushEvent({.type = AcpEvent::Type::Info,
                   .text = "This agent cannot resume sessions. Starting a new one."});
        resumeSessionId_.clear();
    }
    conn_->newSession(cwd_, mcpServers_,
                      [this](acp::Response res) { onSessionOpened("session/new", res); });
}

namespace {
    // the useful part of an agent error is often nested in data (gemini wraps a
    // google 403 as -32603 "Internal error"), so look at all of it
    bool isAuthError(const acp::RpcError& err) {
        std::string lower = err.describe() + " " + err.data.dump();
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        for (const char* needle : {"auth", "api key", "unauthorized", "login", "permission_denied",
                                   "forbidden", "\"code\":401", "\"code\":403"}) {
            if (lower.find(needle) != std::string::npos) {
                return true;
            }
        }
        return err.code == -32000;
    }
} // namespace

// acp: session/new answers auth_required until authenticate() succeeds. a remembered
// method (or the api-key one when a key went into the env) is tried once on its own;
// otherwise the user picks from the agent.s methods
void AcpClient::handleAuthError(const acp::RpcError& err) {
    AcpHost::logf(acp::LogLevel::Info, "ACP: agent wants authentication: {}", err.describe());
    if (!authTried_) {
        std::string pick;
        for (const auto& m : authMethods_) {
            if (m.id == preferredAuth_) {
                pick = m.id;
            }
        }
        if (pick.empty() && exportedApiKey_) {
            for (const auto& m : authMethods_) {
                if (m.id.find("api") != std::string::npos) {
                    pick = m.id;
                    break;
                }
            }
        }
        if (!pick.empty()) {
            authTried_ = true;
            beginAuth(pick);
            return;
        }
    }
    pushEvent({.type = AcpEvent::Type::AuthRequired, .authMethods = authMethods_});
}

void AcpClient::authenticateWith(const std::string& methodId) {
    std::string name = methodId;
    for (const auto& m : authMethods_) {
        if (m.id == methodId && !m.name.empty()) {
            name = m.name;
        }
    }
    pushEvent({.type = AcpEvent::Type::Info,
               .text = "Signing in: " + name + ". If a browser window opened, finish there."});
    signingIn_ = true;
    auto done = [this](acp::Response res) {
        signingIn_ = false;
        if (!res.ok()) {
            pushEvent({.type = AcpEvent::Type::Error,
                       .text = "Sign-in failed: " + res.error->describe()});
            pushEvent({.type = AcpEvent::Type::AuthRequired, .authMethods = authMethods_});
            return;
        }
        if (sessionReady_) {
            pushEvent({.type = AcpEvent::Type::Info, .text = "Signed in."});
        } else {
            openSession();
        }
    };
    if (v2_) {
        conn_->authLogin(methodId, std::move(done));
    } else {
        conn_->authenticate(methodId, std::move(done));
    }
}

// before any session: authenticate in place. after one: restart the process and
// authenticate first, which is the only order gemini accepts
void AcpClient::beginAuth(const std::string& methodId) {
    preferredAuth_ = methodId;
    if (!sessionRequested_) {
        authenticateWith(methodId);
        return;
    }
    std::lock_guard lock(restartMutex_);
    pendingRestartAuth_ = methodId;
}

void AcpClient::authenticate(const std::string& methodId) {
    if (!conn_) {
        return;
    }
    authTried_ = true;
    beginAuth(methodId);
}

void AcpClient::tick() {
    if (restartMethod_.empty() && !restartingV1_) {
        {
            std::lock_guard lock(restartMutex_);
            restartMethod_.swap(pendingRestartAuth_);
        }
        if (restartMethod_.empty()) {
            if (!restartV1_.exchange(false))
                return;
            restartingV1_ = true;
        }
        pushEvent({.type = AcpEvent::Type::Info,
                   .text = restartingV1_ ? "Restarting the agent on ACP v1..." : "Restarting the agent to sign in..."});
        // stopping waits up to a second for the process and joins its reader: not
        // here. ponytail: a late reply from the old process still reaches us
        stopping_.start([old = std::shared_ptr<acp::Connection>(std::move(conn_))] {
            if (old)
                old->stop();
            return true;
        });
        sessionReady_ = false;
        turnActive_ = false;
        return;
    }
    if (stopping_.isRunning() && !stopping_.check())
        return;
    if (std::exchange(restartingV1_, false)) {
        forceV1_ = true;
        const StartParams p = startParams_;
        if (auto [ok, err] = start(p.argv, p.cwd, p.mcpUrl, p.mcpName, p.mcpToken, resumeSessionId_, p.extraEnv, preferredAuth_); !ok) {
            pushEvent({.type = AcpEvent::Type::Error, .text = err});
        }
        return;
    }
    const std::string method = std::exchange(restartMethod_, {});
    const StartParams p = startParams_;
    authFirst_ = true;
    auto [ok, err] = start(p.argv, p.cwd, p.mcpUrl, p.mcpName, p.mcpToken, "", p.extraEnv, method);
    if (!ok) {
        pushEvent({.type = AcpEvent::Type::Error, .text = err});
    }
}

void AcpClient::onSessionOpened(const std::string& method, const acp::Response& r) {
    AcpHost::logf(acp::LogLevel::Info, "ACP: {} answered in {:.0f} ms ({:.0f} ms after launch, ok={})", method,
                  msSince(sessionAskedAt_), msSince(launchedAt_), r.ok());
    if (!r.ok()) {
        replayPending_ = false;
        if (isAuthError(*r.error) && !authMethods_.empty()) {
            handleAuthError(*r.error);
            return;
        }
        if (method != "session/new") {
            // pruned, or open in another client (a terminal): the app asks whether to try
            // again or start over, so a conversation is never dropped behind the user's back
            const json& data = r.error->data;
            pushEvent({.type = AcpEvent::Type::ResumeFailed,
                       .text = r.error->describe(),
                       .reason = data.is_object() ? data.value("reason", "") : ""});
            return;
        }
        pushEvent({.type = AcpEvent::Type::Error, .text = r.error->describe()});
        return;
    }
    {
        std::lock_guard lock(stateMutex_);
        sessionId_ = method == "session/new" ? r.result.value("sessionId", "") : resumeSessionId_;
    }
    if (!v2_) {
        pushEvent({.type = AcpEvent::Type::ConfigOptions,
                   .configOptions = acp::configOptionsFromJson(r.result)});
    } else {
        pushEvent({.type = AcpEvent::Type::ConfigOptions, .configOptions = configFromV2(r.result)});
        // v2 answers session/new and resume with the commands too, instead of an update
        AcpEvent commands{.type = AcpEvent::Type::Commands};
        for (const auto& raw : r.result.value("availableCommands", json::array())) {
            const auto c = acp::v2::AvailableCommand::fromJson(raw);
            commands.commands.push_back({c.name, c.description, c.inputHint});
        }
        if (!commands.commands.empty()) {
            pushEvent(std::move(commands));
        }
        if (replayPending_) { // the history is still coming: ready at replay_complete
            readyAfterReplay_ = true;
            AcpHost::logf(acp::LogLevel::Info, "ACP: {} answered, waiting for the replay", method);
            return;
        }
    }
    AcpHost::logf(acp::LogLevel::Info, "ACP: {} ready", method);
    sessionOpenedReady();
}

void AcpClient::sessionOpenedReady() {
    json queued;
    {
        std::lock_guard lock(stateMutex_);
        sessionReady_ = true;
        queued.swap(queued_);
    }
    pushEvent({.type = AcpEvent::Type::SessionReady});
    if (!queued.is_null()) {
        prompt(queued);
    }
}

void AcpClient::stop() {
    if (conn_) {
        conn_->stop();
        conn_.reset();
    }
    replayPending_ = readyAfterReplay_ = false; // the reader is joined: its state can go
    sentText_.clear();
    toolText_.clear();
    terminalTool_.clear();
    sessionReady_ = false;
    turnActive_ = false;
    std::lock_guard lock(stateMutex_);
    queued_ = json();
}

bool AcpClient::isRunning() const {
    return conn_ && conn_->isRunning();
}

bool AcpClient::isSessionReady() const {
    return sessionReady_ && isRunning();
}

bool AcpClient::isTurnActive() const {
    return turnActive_ && isRunning();
}

std::string AcpClient::sessionId() {
    std::lock_guard lock(stateMutex_);
    return sessionId_;
}

void AcpClient::prompt(const json& contentBlocks) {
    if (turnActive_ || !isRunning()) {
        return;
    }
    {
        // sent from the reader thread when the session opens: an app whose ui loop is
        // asleep (a window in the background) still gets its first prompt out
        std::lock_guard lock(stateMutex_);
        if (!sessionReady_) {
            queued_ = contentBlocks;
            return;
        }
    }
    turnActive_ = true;
    if (v2_) {
        // answered at insertion; the turn ends at an idle state_update (sessionUpdate). an error
        // here means the prompt never went in
        conn_->prompt(acp::v2::PromptRequest{sessionId(), contentBlocks, "", {}}, [this](acp::Response r) {
            if (r.ok()) {
                return;
            }
            turnActive_ = false;
            if (isAuthError(*r.error) && !authMethods_.empty()) {
                authTried_ = false;
                handleAuthError(*r.error);
                return;
            }
            pushEvent({.type = AcpEvent::Type::Error, .text = r.error->describe()});
        });
        return;
    }
    conn_->prompt(sessionId(), contentBlocks, [this](acp::Response r) {
        turnActive_ = false;
        if (!r.ok() && isAuthError(*r.error) && !authMethods_.empty()) {
            authTried_ = false; // credentials expired mid-conversation: ask again
            handleAuthError(*r.error);
            return;
        }
        if (!r.ok()) {
            pushEvent({.type = AcpEvent::Type::Error, .text = r.error->describe()});
            return;
        }
        pushEvent({.type = AcpEvent::Type::TurnEnded, .text = r.result.value("stopReason", "")});
    });
}

void AcpClient::steer(const json& contentBlocks) {
    if (!steering_ || !isRunning() || !isSessionReady()) {
        pushEvent({.type = AcpEvent::Type::SteerResult, .text = "unsupported"});
        return;
    }
    // promptRequired: an idle agent does not start a turn of its own, the app sends it as a prompt
    conn_->request("_session/steering",
                   {{"sessionId", sessionId()}, {"prompt", contentBlocks}, {"_meta", {{"steering", {{"idleBehavior", "promptRequired"}}}}}},
                   [this](acp::Response r) {
                       if (!r.ok()) {
                           pushEvent({.type = AcpEvent::Type::SteerResult, .text = "error", .reason = r.error->describe()});
                           return;
                       }
                       pushEvent({.type = AcpEvent::Type::SteerResult, .text = r.result.value("outcome", "")});
                   });
}

void AcpClient::listSessions() {
    if (!isSessionReady() || !listSessions_) {
        return;
    }
    acp::ListSessionsRequest request;
    request.cwd = cwd_;
    conn_->listSessions(request, [this](acp::Response r) {
        if (r.ok()) {
            pushEvent({.type = AcpEvent::Type::Sessions,
                       .sessions = acp::ListSessionsResponse::fromJson(r.result).sessions});
        }
    });
}

void AcpClient::cancelTurn() {
    if (isSessionReady()) {
        conn_->cancel(sessionId());
    }
}

void AcpClient::setConfigOption(const std::string& configId, std::string value) {
    if (!isSessionReady()) {
        return;
    }
    auto done = [this](acp::Response r) {
        if (!r.ok()) {
            pushEvent({.type = AcpEvent::Type::Error,
                       .text = "Could not change agent setting: " + r.error->describe()});
            return;
        }
        pushEvent({.type = AcpEvent::Type::ConfigOptions,
                   .configOptions = v2_ ? configFromV2(r.result) : acp::configOptionsFromJson(r.result)});
    };
    if (v2_) {
        conn_->setSessionConfigOption(acp::v2::SetSessionConfigOptionRequest{sessionId(), configId, "", value, {}}, std::move(done));
    } else {
        conn_->setSessionConfigOption(sessionId(), configId, std::move(value), std::move(done));
    }
}

void AcpClient::respondPermission(const json& rpcId, const std::string& optionId) {
    {
        // the agent withdrew it: answered cancelled already, a late click goes nowhere
        std::lock_guard lock(stateMutex_);
        std::erase(openPermissions_, rpcId);
        if (std::erase(withdrawn_, rpcId) > 0) {
            return;
        }
    }
    if (conn_) {
        conn_->respondPermission(rpcId, optionId);
    }
}

std::vector<AcpEvent> AcpClient::drainEvents() {
    std::lock_guard lock(stateMutex_);
    std::vector<AcpEvent> out;
    out.swap(events_);
    return out;
}

void AcpClient::pushEvent(AcpEvent ev) {
    std::lock_guard lock(stateMutex_);
    events_.push_back(std::move(ev));
    AcpHost::wake(); // reader thread: wake the idle loop to drain it
}

// ---------------------------------------------------------------- acp::Client

void AcpClient::sessionUpdate(const acp::SessionNotification& n) {
    using K = acp::SessionUpdate::Kind;
    const auto& u = n.update;
    AcpEvent ev;
    switch (u.kind) {
    case K::UserMessageChunk:
    case K::AgentMessageChunk:
    case K::AgentThoughtChunk:
        if (u.text.empty()) {
            return;
        }
        ev.type = u.kind == K::UserMessageChunk    ? AcpEvent::Type::UserMessageDelta
                  : u.kind == K::AgentMessageChunk ? AcpEvent::Type::MessageDelta
                                                   : AcpEvent::Type::ThoughtDelta;
        ev.text = u.text;
        break;
    case K::ToolCall:
    case K::ToolCallUpdate:
        ev.type = u.kind == K::ToolCall ? AcpEvent::Type::ToolCall : AcpEvent::Type::ToolCallUpdate;
        ev.tool.id = u.toolCall.id;
        ev.tool.title = u.toolCall.title;
        ev.tool.kind = u.toolCall.kind;
        ev.tool.status = u.toolCall.status;
        {
            std::string& sent = toolText_[u.toolCall.id];
            setToolText(ev.tool, sent, toolText(u.toolCall.meta, u.toolCall.contentText(), u.toolCall.rawOutput, sent));
        }
        for (const auto& location : u.toolCall.locationList()) {
            ev.tool.paths.push_back(location.path);
        }
        for (const auto& item : u.toolCall.content.is_array() ? u.toolCall.content : json::array()) {
            if (item.is_object() && item.value("type", "") == "diff") {
                const auto text = [&](const char* key) {
                    const auto it = item.find(key);
                    return it != item.end() && it->is_string() ? it->get<std::string>() : std::string();
                };
                ev.tool.diffs.push_back({text("path"), text("oldText"), text("newText")});
            }
        }
        break;
    case K::Plan:
        ev.type = AcpEvent::Type::Plan;
        ev.plan = u.plan;
        break;
    case K::AvailableCommandsUpdate:
        ev.type = AcpEvent::Type::Commands;
        for (const auto& c : u.commands) {
            ev.commands.push_back({c.name, c.description, c.inputHint});
        }
        break;
    case K::ConfigOptionsUpdate:
        ev.type = AcpEvent::Type::ConfigOptions;
        ev.configOptions = u.configOptions;
        break;
    case K::UsageUpdate:
        ev.type = AcpEvent::Type::Usage;
        ev.used = u.used;
        ev.size = u.size;
        if (u.cost.is_object() && u.cost.contains("amount") && u.cost["amount"].is_number()) {
            ev.cost = u.cost["amount"].get<double>();
        }
        break;
    case K::SessionInfoUpdate:
        if (u.title.empty()) {
            return;
        }
        ev.type = AcpEvent::Type::Title;
        ev.text = u.title;
        break;
    default:
        return; // current_mode_update and unknown kinds
    }
    pushEvent(std::move(ev));
}

void AcpClient::requestPermission(const acp::PermissionRequest& req) {
    AcpEvent ev;
    ev.type = AcpEvent::Type::Permission;
    ev.permission.rpcId = req.rpcId;
    ev.permission.title = req.toolCall.title.empty() ? "Agent action" : req.toolCall.title;
    ev.permission.options = req.options;
    pushEvent(std::move(ev));
}

// ---------------------------------------------------------------- acp::v2::Client

// thread.cpp appends message text, so a whole-message upsert (or a chunk after one) sends only
// what has not been sent for that message yet.
// shortcut: an upsert that rewrites text already shown is dropped (logged); needs a replace
// event in thread.cpp if an agent does that
void AcpClient::pushText(AcpEvent::Type type, const std::string& messageId, const std::string& text, bool whole) {
    std::string& sent = sentText_[messageId];
    std::string add = text;
    if (whole) {
        if (!text.starts_with(sent)) {
            AcpHost::logf(acp::LogLevel::Warn, "ACP: message {} rewritten by the agent; not shown", messageId);
            return;
        }
        add = text.substr(sent.size());
    }
    if (add.empty()) {
        return;
    }
    sent += add;
    pushEvent({.type = type, .text = std::move(add)});
}

void AcpClient::sessionUpdate(const acp::v2::SessionNotification& n) {
    using K = acp::v2::SessionUpdate::Kind;
    using T = AcpEvent::Type;
    const auto& u = n.update;
    const auto str = [](const acp::v2::Field& f) { return acp::v2::fieldString(f); };
    AcpEvent ev;
    switch (u.kind) {
    case K::UserMessageChunk:
    case K::UserMessage:
        if (!replayPending_) {
            return; // the agent echoes the prompt it inserted; the app shows it already
        }
        pushText(T::UserMessageDelta, u.messageId, u.text, u.kind == K::UserMessage);
        return;
    case K::AgentMessageChunk:
    case K::AgentMessage:
        pushText(T::MessageDelta, u.messageId, u.text, u.kind == K::AgentMessage);
        return;
    case K::AgentThoughtChunk:
    case K::AgentThought:
        pushText(T::ThoughtDelta, u.messageId, u.text, u.kind == K::AgentThought);
        return;
    case K::StateUpdate:
        if (replayPending_) {
            return; // states from the replayed history, not this connection's turn
        }
        if (u.state == "running" || u.state == "requires_action") {
            turnActive_ = true; // also a prompt another client sent, or a queued one starting
            return;
        }
        if (u.state != "idle" || !turnActive_.exchange(false)) {
            return; // the idle a resume starts with
        }
        sentText_.clear();
        toolText_.clear();
        terminalTool_.clear();
        if (u.stopReason == "error" && u.error) {
            if (isAuthError(*u.error) && !authMethods_.empty()) {
                authTried_ = false; // credentials expired mid-conversation: ask again
                handleAuthError(*u.error);
                return;
            }
            pushEvent({.type = T::Error, .text = u.error->describe()});
            return;
        }
        pushEvent({.type = T::TurnEnded, .text = u.stopReason});
        return;
    case K::ReplayComplete:
        replayPending_ = false;
        sentText_.clear();
        toolText_.clear();
        terminalTool_.clear();
        if (readyAfterReplay_.exchange(false)) {
            AcpHost::logf(acp::LogLevel::Info, "ACP: replay complete, session ready");
            sessionOpenedReady();
        }
        return;
    case K::ToolCallUpdate:
    case K::ToolCallContentChunk: {
        const bool chunk = u.kind == K::ToolCallContentChunk;
        const std::string id = chunk ? u.toolCallId : u.toolCall.toolCallId;
        const bool seen = toolText_.contains(id);
        std::string& sent = toolText_[id];
        // the first update creates the call; content comes whole (sent again on each update) or in chunks
        ev.type = seen ? T::ToolCallUpdate : T::ToolCall;
        ev.tool.id = id;
        if (chunk) {
            const json& item = u.content;
            ev.tool.output = acp::contentBlockText(item.is_object() && item.contains("content") ? item["content"] : item);
            sent += ev.tool.output;
        } else {
            const auto& c = u.toolCall;
            ev.tool.title = str(c.title);
            ev.tool.kind = str(c.kind);
            ev.tool.status = str(c.status);
            setToolText(ev.tool, sent, toolText(c.meta.value_or(json()), c.content ? c.contentText() : std::string(),
                                                c.rawOutput.value_or(json()), sent));
            if (c.content) {
                for (const auto& item : c.content->is_array() ? *c.content : json::array()) {
                    if (item.is_object() && item.value("type", "") == "terminal" && item.contains("terminalId")) {
                        terminalTool_[item.value("terminalId", "")] = id; // its output comes as terminal_output_chunk
                    }
                    if (item.is_object() && item.value("type", "") == "diff") {
                        for (auto& d : diffsFromV2(item)) {
                            ev.tool.diffs.push_back(std::move(d));
                        }
                    }
                }
            }
            if (c.locations && c.locations->is_array()) {
                for (const auto& l : *c.locations) {
                    if (l.is_object() && l.contains("path") && l["path"].is_string()) {
                        ev.tool.paths.push_back(l["path"].get<std::string>());
                    }
                }
            }
            if (ev.tool.paths.empty()) {
                for (const auto& d : ev.tool.diffs) {
                    ev.tool.paths.push_back(d.path);
                }
            }
        }
        break;
    }
    case K::TerminalUpdate:
    case K::TerminalOutputChunk: {
        // a command's output, shown under the tool call that runs it: base64 in terminal_output_chunk's
        // data or terminal_update's output.data (claude-agent-acp names the terminal after the call).
        // shortcut: output for a terminal no tool call has named yet (and whose id is not a call's) is dropped
        const auto owner = terminalTool_.find(u.terminalId);
        const std::string id = owner != terminalTool_.end() ? owner->second : u.terminalId;
        if (!toolText_.contains(id)) {
            return;
        }
        std::string data = u.data;
        if (u.kind == K::TerminalUpdate) {
            const json output = u.raw.is_object() ? u.raw.value("output", json()) : json();
            data = output.is_object() ? output.value("data", "") : "";
        }
        ev.type = T::ToolCallUpdate;
        ev.tool.id = id;
        ev.tool.output = fromBase64(data);
        if (ev.tool.output.empty()) {
            return;
        }
        break;
    }
    case K::PlanUpdate:
        ev.type = T::Plan;
        ev.plan = u.entries;
        if (u.planType == "markdown" && !u.markdown.empty()) {
            ev.plan.push_back({u.markdown, "medium", "in_progress", {}}); // shortcut: one entry, as text
        }
        break;
    case K::PlanRemoved:
        ev.type = T::Plan; // empty: the plan on screen clears
        break;
    case K::AvailableCommandsUpdate:
        ev.type = T::Commands;
        for (const auto& c : u.commands) {
            ev.commands.push_back({c.name, c.description, c.inputHint});
        }
        break;
    case K::ConfigOptionUpdate:
        ev.type = T::ConfigOptions;
        ev.configOptions = configFromV2(u.raw);
        break;
    case K::UsageUpdate:
        ev.type = T::Usage;
        ev.used = u.used;
        ev.size = u.size;
        if (u.cost && u.cost->is_object() && u.cost->contains("amount") && (*u.cost)["amount"].is_number()) {
            ev.cost = (*u.cost)["amount"].get<double>();
        }
        break;
    case K::SessionInfoUpdate:
        if (str(u.title).empty()) {
            return;
        }
        ev.type = T::Title;
        ev.text = str(u.title);
        break;
    case K::Notice:
        ev.type = T::Info;
        ev.text = u.noticeTitle + (u.description.empty() ? "" : ": " + u.description);
        if (ev.text.empty()) {
            return;
        }
        break;
    default:
        return; // terminals, compaction, subagents and unknown kinds
    }
    pushEvent(std::move(ev));
}

void AcpClient::requestPermission(const acp::v2::PermissionRequest& req) {
    AcpEvent ev;
    ev.type = AcpEvent::Type::Permission;
    ev.permission.rpcId = req.rpcId;
    std::string title = req.title;
    if (title.empty()) {
        title = acp::v2::fieldString(req.toolCall.title);
    }
    if (title.empty()) {
        title = "Agent action";
    }
    if (!req.description.empty()) {
        title += "\n" + req.description;
    }
    if (req.subjectType == "command" && !req.command.empty()) {
        title += "\n$ " + req.command; // the command subject: what would run
    }
    ev.permission.title = std::move(title);
    ev.permission.options = req.options;
    {
        std::lock_guard lock(stateMutex_);
        openPermissions_.push_back(req.rpcId);
    }
    pushEvent(std::move(ev));
}

// $/cancel_request: the agent no longer needs an answer (it moved on). answered cancelled once;
// the card stays, and its click is a no-op (respondPermission)
void AcpClient::cancelRequest(const acp::v2::CancelRequestNotification& n) {
    {
        std::lock_guard lock(stateMutex_);
        if (std::erase(openPermissions_, n.requestId) == 0) {
            return; // answered already, or not a permission
        }
        withdrawn_.push_back(n.requestId);
    }
    if (conn_) {
        conn_->respondPermission(n.requestId, "");
    }
    pushEvent({.type = AcpEvent::Type::Info, .text = "The agent withdrew its request."});
}

void AcpClient::agentStderr(const std::string& line) {
    AcpHost::logf(acp::LogLevel::Info, "ACP agent stderr: {}", line);
    trace('!', line);
    std::lock_guard lock(stateMutex_);
    stderrTail_.push_back(line);
    if (stderrTail_.size() > 12)
        stderrTail_.erase(stderrTail_.begin());
}

void AcpClient::agentExited() {
    sessionReady_ = false;
    signingIn_ = false;
    turnActive_ = false;
    std::string tail;
    {
        std::lock_guard lock(stateMutex_);
        for (const auto& line : stderrTail_)
            tail += (tail.empty() ? "" : "\n") + line;
        stderrTail_.clear();
    }
    pushEvent({.type = AcpEvent::Type::Exited, .text = std::move(tail)});
}

std::unique_ptr<acp::Transport> AcpClient::traced(std::unique_ptr<acp::Transport> inner) {
    return std::make_unique<TracedTransport>(std::move(inner), [this](char dir, const std::string& line) { trace(dir, line); });
}

void AcpClient::trace(char dir, const std::string& line) {
    constexpr size_t keep = 3000, longest = 8000; // lines kept; a line is cut (a pasted image is megabytes)
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard lock(wireMutex_);
    wire_.push_back({dir, ms, line.size() > longest ? line.substr(0, longest) + "... (" + std::to_string(line.size()) + " bytes)" : line});
    if (wire_.size() > keep) {
        wire_.erase(wire_.begin(), wire_.begin() + static_cast<std::ptrdiff_t>(wire_.size() - keep));
    }
    ++wireCount_;
}

std::vector<AcpClient::WireLine> AcpClient::wire(size_t& count) {
    std::lock_guard lock(wireMutex_);
    count = wireCount_;
    return wire_;
}

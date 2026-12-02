#include "core.hpp"
#include "core_wire.hpp"
#include "trace.hpp"
#include <algorithm>
#include <chrono>
#include <format>
#include <functional>

using json = nlohmann::json;

namespace {

    struct CoreError {
        std::string kind, message;
    };

    uint64_t print(const Item& i) {
        // shortcut: sizes stand for content, so an edit that keeps a text's length is missed until the
        // item changes again; a streamed reply and a tool's output only ever grow
        uint64_t h = static_cast<uint64_t>(i.kind);
        auto mix = [&](uint64_t v) { h = h * 1099511628211ULL + v + 0x9e3779b97f4a7c15ULL; };
        mix(i.text.size());
        mix(i.toolOutput.size());
        mix(std::hash<std::string>{}(i.toolStatus));
        mix(std::hash<std::string>{}(i.choice));
        mix(i.answered);
        mix(i.terminalSignIn);
        mix(i.changes.size());
        mix(i.plan.size());
        for (const auto& e : i.plan) {
            mix(std::hash<std::string>{}(e.status));
        }
        mix(i.files.size());
        mix(i.filesChanged);
        mix(i.loadEarlier);
        return h;
    }

    long long nowMs() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    json errorReply(const json& id, const CoreError& e) {
        return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", e.message}, {"data", {{"kind", e.kind}}}}}};
    }

} // namespace

Core::Core(Store::Data& data, std::string instance) : data_(data), log_(std::move(instance)) {
    for (auto& t : data_.threads) {
        registerThread(*t);
    }
}

void Core::registerThread(Thread& t) {
    const std::string id = "t" + std::to_string(nextThread_++);
    byId_[id] = &t;
    ids_[&t] = id;
    Shown& s = shown_[id];
    s.record = recordOf(id, t);
    emit(id, "created", {{"record", s.record}});
}

json Core::recordOf(const std::string& id, const Thread& t) const {
    json queue = json::array();
    for (const auto& q : t.queue) {
        queue.push_back(q.text);
    }
    json commands = json::array();
    for (const auto& c : t.commands) {
        commands.push_back({{"name", c.name}, {"description", c.description}, {"hint", c.hint}});
    }
    return {{"id", id},
            {"commands", commands},
            {"terminalCommand", t.terminalCommand},
            {"agentOn", t.hasAgent()},
            {"following", t.following()},
            {"watching", t.watching()},
            {"newSession", t.newSession()},
            {"reconnecting", t.reconnecting()},
            {"loadingHistory", t.loadingHistory()},
            {"startStep", t.startStep()},
            {"worktree", t.wantWorktree},
            {"title", t.title},
            {"cwd", t.cwd},
            {"root", t.root},
            {"meta", t.meta},
            {"mcp", !t.mcp.url.empty()}, // set or not: the url and token stay in the core
            {"agent", t.agentId},
            {"host", t.host},
            {"session", t.sessionId},
            {"archived", t.archived},
            {"renamed", t.renamed},
            {"pinned", t.pinnedAt},
            {"updated", t.updatedAt},
            {"busy", t.busy()},
            {"needsAnswer", t.needsAnswer()},
            {"errored", t.errored},
            {"unread", t.unread},
            {"starting", t.starting()},
            {"replaying", t.replaying()},
            {"queue", queue},
            {"config", acp::configOptionsToJson(t.config)},
            {"contextUsed", t.contextUsed},
            {"contextSize", t.contextSize},
            {"cost", t.cost}};
}

void Core::emit(const std::string& id, const std::string& type, json data) {
    const auto e = log_.add(id, type, std::move(data));
    const std::string line =
        json{{"jsonrpc", "2.0"}, {"method", "event"}, {"params", {{"thread", e.thread}, {"seq", e.seq}, {"type", e.type}, {"data", e.data}}}}.dump();
    for (auto& [_, c] : clients_) {
        if (!c.subscribed) {
            continue;
        }
        c.out.push_back(line);
        if (c.out.size() > kQueueLimit) { // too slow: its queue is dropped, it resubscribes and resumes
            c.out.clear();
            c.subscribed = false;
            c.behind = true;
        }
    }
}

void Core::poll() {
    if (exitWhenIdle_) {
        if (!clients_.empty() || anyBusy()) {
            idleSince_ = {};
        } else if (idleSince_ == std::chrono::steady_clock::time_point{}) {
            idleSince_ = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - idleSince_ > std::chrono::seconds(30)) {
            trace::event("core.stop", "reason=idle-after-clients-left");
            stop_ = true;
        }
    }
    for (auto& t : data_.threads) {
        if (!ids_.contains(t.get())) {
            registerThread(*t);
            changed_ = true;
        }
        t->poll();
        if (t->takeChanged()) {
            changed_ = true;
        }
        const std::string& id = ids_[t.get()];
        Shown& s = shown_[id];
        const json record = recordOf(id, *t);
        t->terminalCommand.clear(); // sent once, in this record: a client runs it in its terminal
        if (record != s.record) {
            json diff = json::object();
            for (const auto& [k, v] : record.items()) {
                if (!s.record.contains(k) || s.record[k] != v) {
                    diff[k] = v;
                }
            }
            s.record = record;
            emit(id, "record", diff);
        }
        std::vector<uint64_t> prints;
        prints.reserve(t->items.size());
        for (const auto& item : t->items) {
            prints.push_back(print(item));
        }
        if (prints == s.prints) {
            continue;
        }
        size_t from = 0;
        while (from < prints.size() && from < s.prints.size() && prints[from] == s.prints[from]) {
            ++from;
        }
        s.items.resize(from);
        json sent = json::array();
        for (size_t i = from; i < t->items.size(); ++i) {
            s.items.push_back(CoreWire::toJson(t->items[i]));
            sent.push_back(s.items.back());
        }
        s.prints = std::move(prints);
        emit(id, "items", {{"from", from}, {"items", sent}});
    }
}

bool Core::anyBusy() const {
    return std::ranges::any_of(data_.threads, [](const auto& t) { return t->busy() || t->starting(); });
}

Core::ClientId Core::connect() {
    clients_[nextClient_] = {};
    return nextClient_++;
}

void Core::disconnect(ClientId client) {
    clients_.erase(client);
}

std::vector<std::string> Core::drain(ClientId client) {
    std::vector<std::string> out;
    const auto it = clients_.find(client);
    if (it == clients_.end()) {
        return out;
    }
    auto& c = it->second;
    if (std::exchange(c.behind, false)) {
        out.push_back(json{{"jsonrpc", "2.0"}, {"method", "missed"}, {"params", {{"instance", log_.instance()}}}}.dump());
    }
    out.insert(out.end(), c.out.begin(), c.out.end());
    c.out.clear();
    return out;
}

Thread& Core::need(const json& params) {
    const auto it = byId_.find(params.value("thread", ""));
    if (it == byId_.end()) {
        throw CoreError{"not_found", "no thread " + params.value("thread", "")};
    }
    return *it->second;
}

json Core::stateOf() const {
    return Store::stateJson(data_);
}

json Core::snapshotOf(const std::string& id, const Thread& t, const json* resume) {
    if (resume && resume->contains(id)) {
        if (const auto events = log_.after(id, (*resume)[id].get<uint64_t>())) {
            json list = json::array();
            for (const auto& e : *events) {
                list.push_back({{"seq", e.seq}, {"type", e.type}, {"data", e.data}});
            }
            return {{"id", id}, {"seq", log_.seq(id)}, {"events", list}};
        }
    }
    const Shown& s = shown_.at(id);
    return {{"id", id}, {"seq", log_.seq(id)}, {"record", recordOf(id, t)}, {"items", s.items}};
}

json Core::call(Client& client, const std::string& method, const json& params) {
    if (!params.is_object()) { // a call with no params (null) reads as none, not a crash
        return call(client, method, json::object());
    }
    if (method == "hello") {
        const int lo = params.value("min", kGeneration), hi = params.value("max", kGeneration);
        if (lo > kGeneration || hi < kGeneration) {
            throw CoreError{"unsupported_generation", "this core speaks generation " + std::to_string(kGeneration)};
        }
        return {{"generation", kGeneration}, {"instance", log_.instance()}, {"features", json::array({"resume", "request-id"})}, {"exe", exe_}};
    }
    if (method == "subscribe") {
        const json* resume = params.contains("resume") && params.value("instance", "") == log_.instance() ? &params["resume"] : nullptr;
        client.subscribed = true;
        json threads = json::array();
        for (const auto& owned : data_.threads) { // the list's order, not the ids'
            if (ids_.contains(owned.get())) {
                threads.push_back(snapshotOf(ids_.at(owned.get()), *owned, resume));
            }
        }
        json projects = json::array();
        for (const auto& p : data_.projects) {
            projects.push_back({{"host", p.host}, {"cwd", p.cwd}});
        }
        return {{"instance", log_.instance()}, {"threads", threads}, {"projects", projects}, {"state", stateOf()}};
    }
    if (method == "thread.create") {
        const std::string cwd = params.value("cwd", ""), agent = params.value("agent", "");
        if (cwd.empty() || agent.empty()) {
            throw CoreError{"invalid", "cwd and agent are needed"};
        }
        // identity is (host, session): a second create for a session the core already holds (two clients importing the same history,
        // an import racing its own echo) is answered with the existing thread
        if (const std::string session = params.value("session", ""); !session.empty()) {
            const std::string host = params.value("host", "");
            for (auto& have : data_.threads) {
                if (have->sessionId == session && have->host == host && ids_.contains(have.get())) {
                    const std::string existing = ids_[have.get()];
                    trace::event("thread.dedupe", std::format("kept={} dropped=new session={} reason=create", existing, session));
                    return {{"thread", existing}, {"seq", log_.seq(existing)}, {"record", shown_[existing].record}};
                }
            }
        }
        auto t = std::make_unique<Thread>(cwd, agent, params.value("host", ""));
        t->root = params.value("root", "");
        t->title = params.value("title", "");
        t->sessionId = params.value("session", "");
        t->updatedAt = params.value("updated", 0LL);
        t->wantWorktree = params.value("worktree", false);
        t->meta = params.value("meta", json());
        if (params.contains("mcp")) {
            const auto& m = params["mcp"];
            t->mcp = {m.value("url", ""), m.value("name", ""), m.value("token", "")};
        }
        t->wanted = params.value("wanted", std::map<std::string, std::string>{});
        t->seedConfig();
        const Store::Project project{t->host, t->projectDir()};
        if (std::ranges::find(data_.projects, project) == data_.projects.end()) {
            data_.projects.push_back(project);
        }
        data_.threads.push_back(std::move(t));
        registerThread(*data_.threads.back());
        changed_ = true;
        const std::string made = ids_[data_.threads.back().get()];
        return {{"thread", made}, {"seq", log_.seq(made)}, {"record", shown_[made].record}};
    }
    if (method == "state.set") { // what the core owns besides threads; the other clients are told
        if (params.contains("agents")) {
            data_.agents = params["agents"].get<std::vector<std::string>>();
        }
        if (params.contains("machines")) {
            data_.machines = params["machines"].get<std::vector<std::string>>();
        }
        if (params.contains("importAsked")) {
            data_.importAsked = params["importAsked"].get<std::vector<std::string>>();
        }
        if (params.contains("defaults")) {
            data_.defaults = params["defaults"].get<std::map<std::string, std::map<std::string, std::string>>>();
        }
        if (params.contains("projects")) {
            data_.projects.clear();
            for (const auto& p : params["projects"]) {
                data_.projects.push_back({p.value("host", ""), p.value("cwd", "")});
            }
        }
        changed_ = true;
        const std::string line = json{{"jsonrpc", "2.0"}, {"method", "state"}, {"params", stateOf()}}.dump();
        for (auto& [id, c] : clients_) {
            if (c.subscribed && &c != &client) {
                c.out.push_back(line);
            }
        }
        return json::object();
    }
    if (method == "server.stop") {
        // a window quitting asks "if idle": another window attached, or a turn running, keeps the core (and its agents)
        // up, and it leaves by itself once the last client is gone and the turns are over
        if (params.value("ifIdle", false) && (clients_.size() > 1 || anyBusy())) {
            exitWhenIdle_ = true;
            trace::event("core.stop-deferred", std::format("clients={} busy={}", clients_.size(), busyCount()));
            return {{"stopped", false}};
        }
        stop_ = true;
        return {{"stopped", true}};
    }
    Thread& t = need(params);
    if (method == "thread.remove") {
        const std::string id = params.value("thread", "");
        t.cancel("thread-remove");
        emit(id, "removed", json::object());
        log_.forget(id);
        shown_.erase(id);
        byId_.erase(id);
        ids_.erase(&t);
        std::erase_if(data_.threads, [&](const auto& owned) { return owned.get() == &t; }); // stops its agent
        changed_ = true;
        return json::object();
    }
    if (method == "thread.signIn" || method == "thread.continueSignIn") {
        const size_t index = params.value("index", size_t(0));
        if (index >= t.items.size() || t.items[index].kind != Item::Kind::Auth) {
            throw CoreError{"stale", "that sign-in is gone"};
        }
        Item& item = t.items[index];
        if (method == "thread.continueSignIn") {
            t.continueAfterTerminalSignIn(item);
            return json::object();
        }
        const auto m = std::ranges::find(item.authMethods, params.value("method", ""), &acp::AuthMethod::id);
        if (m == item.authMethods.end()) {
            throw CoreError{"invalid", "no such method"};
        }
        t.signIn(item, *m);
        return json::object();
    }
    if (method == "thread.read") {
        t.unread = false;
        return json::object();
    }
    if (method == "thread.dropQueued") {
        const size_t index = params.value("index", size_t(0));
        if (index < t.queue.size()) {
            t.queue.erase(t.queue.begin() + static_cast<std::ptrdiff_t>(index));
        }
        return json::object();
    }
    if (method == "thread.open") {
        t.open();
    } else if (method == "thread.send") {
        t.send(params.value("text", ""), params.value("files", std::vector<std::string>{}), params.value("blocks", json()));
    } else if (method == "thread.cancel") {
        t.cancel("window-call");
    } else if (method == "thread.wake") {
        t.wake();
    } else if (method == "thread.retryResume") {
        t.retryResume();
    } else if (method == "thread.startOver") {
        t.startOver();
    } else if (method == "thread.release") {
        t.release();
    } else if (method == "thread.loadEarlier") {
        t.loadEarlier();
    } else if (method == "thread.sendNow") {
        t.sendNow(params.value("index", size_t(0)));
    } else if (method == "thread.setMcp") { // the token is not saved: a client sends it again after a core restart
        return {{"applied", t.setMcp({params.value("url", ""), params.value("name", ""), params.value("token", "")})}};
    } else if (method == "thread.setMeta") {
        t.meta = params.value("meta", json());
        changed_ = true;
    } else if (method == "thread.setWorktree") {
        t.wantWorktree = params.value("value", false);
    } else if (method == "thread.setOption") {
        t.setConfig(params.value("id", ""), params.value("value", ""));
    } else if (method == "thread.archive") {
        t.archived = params.value("archived", true);
        if (t.archived) {
            t.pinnedAt = 0; // archiving unpins
        }
        changed_ = true;
    } else if (method == "thread.rename") {
        t.title = params.value("title", "");
        t.renamed = true;
        changed_ = true;
    } else if (method == "thread.pin") {
        t.pinnedAt = params.value("pinned", true) ? nowMs() : 0;
        changed_ = true;
    } else if (method == "permission.answer") {
        const size_t index = params.value("index", size_t(0));
        if (index >= t.items.size() || t.items[index].kind != Item::Kind::Permission || t.items[index].answered ||
            t.items[index].permission.rpcId.dump() != params.value("prompt", "")) {
            throw CoreError{"stale", "that prompt is gone or already answered"}; // answered elsewhere, or a restarted turn
        }
        Item& item = t.items[index];
        const auto option = std::ranges::find(item.permission.options, params.value("option", ""), &AcpPermissionOption::optionId);
        if (option == item.permission.options.end()) {
            throw CoreError{"invalid", "no such option"};
        }
        t.answerPermission(item, *option);
    } else {
        throw CoreError{"unknown_method", method};
    }
    return json::object();
}

std::string Core::handle(ClientId clientId, const std::string& line) {
    const auto it = clients_.find(clientId);
    if (it == clients_.end()) {
        return {};
    }
    Client& client = it->second;
    const json req = json::parse(line, nullptr, false);
    if (!req.is_object() || !req.contains("method")) {
        return errorReply(nullptr, {"invalid", "not a request"}).dump();
    }
    const json id = req.value("id", json());
    const json params = req.value("params", json::object());
    // a repeat of a request already answered gets the same answer: a retry after a drop does not act twice
    const std::string request = params.value("request", "");
    if (!request.empty()) {
        for (const auto& [seenId, reply] : client.seen) {
            if (seenId == request) {
                return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::parse(reply)}}.dump();
            }
        }
    }
    try {
        const json result = call(client, req["method"].get<std::string>(), params);
        if (!request.empty()) {
            client.seen.emplace_back(request, result.dump());
            if (client.seen.size() > 64) {
                client.seen.pop_front();
            }
        }
        return id.is_null() ? std::string() : json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
    } catch (const CoreError& e) {
        return errorReply(id, e).dump();
    } catch (const std::exception& e) {
        return errorReply(id, {"invalid", e.what()}).dump();
    }
}

int Core::busyCount() const {
    return static_cast<int>(std::ranges::count_if(data_.threads, [](const auto& t) { return t->busy(); }));
}

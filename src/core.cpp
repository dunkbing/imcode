#include "core.hpp"
#include "core_wire.hpp"
#include <algorithm>
#include <chrono>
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
    return {{"id", id},
            {"title", t.title},
            {"cwd", t.cwd},
            {"root", t.root},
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
    if (method == "hello") {
        const int lo = params.value("min", kGeneration), hi = params.value("max", kGeneration);
        if (lo > kGeneration || hi < kGeneration) {
            throw CoreError{"unsupported_generation", "this core speaks generation " + std::to_string(kGeneration)};
        }
        return {{"generation", kGeneration}, {"instance", log_.instance()}, {"features", json::array({"resume", "request-id"})}};
    }
    if (method == "subscribe") {
        const json* resume = params.contains("resume") && params.value("instance", "") == log_.instance() ? &params["resume"] : nullptr;
        client.subscribed = true;
        json threads = json::array();
        for (const auto& [id, t] : byId_) {
            threads.push_back(snapshotOf(id, *t, resume));
        }
        json projects = json::array();
        for (const auto& p : data_.projects) {
            projects.push_back({{"host", p.host}, {"cwd", p.cwd}});
        }
        return {{"instance", log_.instance()}, {"threads", threads}, {"projects", projects}};
    }
    if (method == "thread.create") {
        const std::string cwd = params.value("cwd", ""), agent = params.value("agent", "");
        if (cwd.empty() || agent.empty()) {
            throw CoreError{"invalid", "cwd and agent are needed"};
        }
        auto t = std::make_unique<Thread>(cwd, agent, params.value("host", ""));
        const Store::Project project{t->host, t->projectDir()};
        if (std::ranges::find(data_.projects, project) == data_.projects.end()) {
            data_.projects.push_back(project);
        }
        data_.threads.push_back(std::move(t));
        registerThread(*data_.threads.back());
        changed_ = true;
        return {{"thread", ids_[data_.threads.back().get()]}};
    }
    if (method == "server.stop") {
        stop_ = true;
        return json::object();
    }
    Thread& t = need(params);
    if (method == "thread.open") {
        t.open();
    } else if (method == "thread.send") {
        t.send(params.value("text", ""), params.value("files", std::vector<std::string>{}));
    } else if (method == "thread.cancel") {
        t.cancel();
    } else if (method == "thread.setOption") {
        t.setConfig(params.value("id", ""), params.value("value", ""));
    } else if (method == "thread.archive") {
        t.archived = params.value("archived", true);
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

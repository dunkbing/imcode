#include "core_client.hpp"
#include "core_wire.hpp"
#include <algorithm>

using json = nlohmann::json;

void CoreClient::start() {
    request("hello", {{"min", 1}, {"max", 1}}, [this](const json&, const json& error) {
        if (error.is_null()) {
            subscribe();
        }
    });
}

void CoreClient::subscribe() {
    json resume = json::object();
    for (const auto& [id, seq] : seq_) {
        resume[id] = seq;
    }
    request("subscribe", {{"instance", instance_}, {"resume", resume}}, [this](const json& result, const json& error) {
        if (error.is_null()) {
            applySubscribe(result);
        }
    });
}

void CoreClient::request(const std::string& method, json params, Done done) {
    const int id = nextId_++;
    if (done) {
        pending_[id] = std::move(done);
    }
    send_(json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}}.dump());
}

void CoreClient::create(json params, std::function<void(Thread&)> done) {
    request("thread.create", std::move(params), [this, done = std::move(done)](const json& result, const json& error) {
        if (!error.is_null() || !done) {
            return;
        }
        const std::string id = result.value("thread", "");
        Thread& t = ensure(id, result.value("record", json::object()));
        t.applyRecord(result.value("record", json::object()));
        seq_.emplace(id, result.value("seq", uint64_t(0)));
        done(t);
    });
}

void CoreClient::call(const std::string& thread, const std::string& method, json params) {
    if (!ready_) {
        return;
    }
    params["thread"] = thread;
    params["request"] = instance_ + "-" + std::to_string(nextRequest_++);
    request(method, std::move(params));
}

Thread* CoreClient::find(const std::string& id) const {
    const auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : it->second;
}

Thread& CoreClient::ensure(const std::string& id, const json& record) {
    if (Thread* have = find(id)) {
        return *have;
    }
    auto t = std::make_unique<Thread>(record.value("cwd", ""), record.value("agent", ""), record.value("host", ""));
    t->attach(this, id);
    Thread& ref = *t;
    data_.threads.push_back(std::move(t));
    byId_[id] = &ref;
    return ref;
}

void CoreClient::applyState(const json& s) {
    data_.agents = s.value("agents", data_.agents);
    data_.machines = s.value("machines", data_.machines);
    data_.importAsked = s.value("importAsked", data_.importAsked);
    data_.defaults = s.value("defaults", data_.defaults);
    if (s.contains("projects")) {
        data_.projects.clear();
        for (const auto& p : s["projects"]) {
            data_.projects.push_back({p.value("host", ""), p.value("cwd", "")});
        }
    }
    if (onState) {
        onState();
    }
}

void CoreClient::applySubscribe(const json& result) {
    instance_ = result.value("instance", "");
    std::vector<std::string> present;
    for (const auto& entry : result.value("threads", json::array())) {
        const std::string id = entry.value("id", "");
        present.push_back(id);
        seq_[id] = entry.value("seq", uint64_t(0));
        if (entry.contains("record")) { // a snapshot of the thread
            Thread& t = ensure(id, entry["record"]);
            t.applyRecord(entry["record"]);
            std::vector<Item> items;
            for (const auto& item : entry.value("items", json::array())) {
                items.push_back(CoreWire::itemFromJson(item));
            }
            t.applyItems(0, std::move(items));
        } else { // only what it missed
            for (const auto& e : entry.value("events", json::array())) {
                applyEvent(id, e.value("seq", uint64_t(0)), e.value("type", ""), e.value("data", json::object()));
            }
            seq_[id] = entry.value("seq", uint64_t(0));
        }
    }
    // threads that went away while the link was down
    std::vector<std::string> gone;
    for (const auto& [id, t] : byId_) {
        if (std::ranges::find(present, id) == present.end()) {
            gone.push_back(id);
        }
    }
    for (const auto& id : gone) {
        applyEvent(id, seq_[id] + 1, "removed", json::object());
    }
    // the list's order is the core's
    std::ranges::stable_sort(data_.threads, {}, [&](const std::unique_ptr<Thread>& t) {
        for (size_t i = 0; i < present.size(); ++i) {
            if (find(present[i]) == t.get()) {
                return i;
            }
        }
        return present.size();
    });
    if (result.contains("state")) {
        applyState(result["state"]);
    }
    ready_ = true;
}

void CoreClient::applyEvent(const std::string& id, uint64_t seq, const std::string& type, const json& data) {
    if (type == "created") {
        if (find(id) && seq <= seq_[id]) {
            return; // a repeat of what the snapshot already holds
        }
        Thread& t = ensure(id, data.value("record", json::object()));
        t.applyRecord(data.value("record", json::object()));
        seq_[id] = seq;
        if (onCreated) {
            onCreated(t);
        }
        return;
    }
    Thread* t = find(id);
    if (t && seq <= seq_[id]) {
        return; // queued before a snapshot that already holds it
    }
    if (!t || seq != seq_[id] + 1) { // unknown thread or a gap: resubscribe, which resumes or snapshots
        if (ready_) {
            ready_ = false;
            subscribe();
        }
        return;
    }
    seq_[id] = seq;
    if (type == "record") {
        t->applyRecord(data);
    } else if (type == "items") {
        std::vector<Item> items;
        for (const auto& item : data.value("items", json::array())) {
            items.push_back(CoreWire::itemFromJson(item));
        }
        t->applyItems(data.value("from", size_t(0)), std::move(items));
    } else if (type == "removed") {
        if (onRemoved) {
            onRemoved(*t);
        }
        byId_.erase(id);
        seq_.erase(id);
        std::erase_if(data_.threads, [&](const auto& owned) { return owned.get() == t; });
    }
}

void CoreClient::feed(const std::string& line) {
    const json msg = json::parse(line, nullptr, false);
    if (!msg.is_object()) {
        return;
    }
    if (msg.contains("method")) {
        const std::string method = msg["method"];
        const json params = msg.value("params", json::object());
        if (method == "event") {
            applyEvent(params.value("thread", ""), params.value("seq", uint64_t(0)), params.value("type", ""), params.value("data", json::object()));
        } else if (method == "missed") {
            ready_ = false;
            subscribe();
        } else if (method == "state") {
            applyState(params);
        }
        return;
    }
    const auto it = pending_.find(msg.value("id", 0));
    if (it == pending_.end()) {
        return;
    }
    const Done done = std::move(it->second);
    pending_.erase(it);
    done(msg.value("result", json()), msg.value("error", json()));
}

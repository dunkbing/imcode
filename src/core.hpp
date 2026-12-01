#pragma once

#include "core_log.hpp"
#include "store.hpp"
#include <chrono>
#include <deque>
#include <map>
#include <string>
#include <vector>

// the core: owns the threads of a Store::Data, turns what they do into events and answers
// the calls of its clients (docs/core.md). no sockets here: a transport feeds handle() lines and
// sends what drain() returns. shortcut: one thread of control, the caller polls and handles
class Core {
public:
    static constexpr int kGeneration = 1;
    using ClientId = int;

    // the threads are `data`'s; the core registers them and adds the ones it creates
    Core(Store::Data& data, std::string instance);

    ClientId connect();
    void disconnect(ClientId client);
    // one request line in; the reply line out (empty for a notification)
    std::string handle(ClientId client, const std::string& line);
    // what is queued for the client: event notifications, a `missed` after an overflow
    std::vector<std::string> drain(ClientId client);

    void poll(); // once per tick: the threads run, what changed becomes events
    // true once after something worth saving changed (a thread, the list)
    bool takeChanged() { return std::exchange(changed_, false); }
    // a client asked the core to stop (server.stop): the process saves and exits
    [[nodiscard]] bool stopRequested() const { return stop_; }
    [[nodiscard]] bool anyBusy() const;
    void setExe(std::string exe) { exe_ = std::move(exe); } // the binary this core runs, told in hello (a window replaces an older one)
    [[nodiscard]] int busyCount() const;

    static constexpr size_t kQueueLimit = 2048; // lines per client; past it the client resubscribes

private:
    struct Shown { // what the clients were last told about a thread
        std::vector<uint64_t> prints; // a cheap fingerprint per item
        std::vector<nlohmann::json> items;
        nlohmann::json record;
    };
    struct Client {
        bool subscribed = false, behind = false;
        std::deque<std::string> out;
        std::deque<std::pair<std::string, std::string>> seen; // request id -> reply, to answer a repeat the same
    };
    nlohmann::json call(Client& client, const std::string& method, const nlohmann::json& params);
    Thread& need(const nlohmann::json& params);
    nlohmann::json stateOf() const;
    nlohmann::json recordOf(const std::string& id, const Thread& t) const;
    nlohmann::json snapshotOf(const std::string& id, const Thread& t, const nlohmann::json* resume);
    void emit(const std::string& id, const std::string& type, nlohmann::json data);
    void registerThread(Thread& t);

    Store::Data& data_;
    CoreLog::Log log_;
    std::map<std::string, Thread*> byId_;
    std::map<const Thread*, std::string> ids_;
    std::map<std::string, Shown> shown_;
    std::map<ClientId, Client> clients_;
    ClientId nextClient_ = 1;
    int nextThread_ = 1;
    bool changed_ = false;
    bool stop_ = false;
    bool exitWhenIdle_ = false; // a window left while others were attached or a turn ran: the core goes when that is over
    std::chrono::steady_clock::time_point idleSince_{};
    std::string exe_;
};

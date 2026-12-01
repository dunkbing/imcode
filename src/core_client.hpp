#pragma once

#include "store.hpp"
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <string>

// the window's end of a core (docs/core.md): turns the core's replies and events into the Threads
// the views already read, and every action of those Threads into a call. no sockets here: the
// transport sends the lines `send` gets and passes what arrives to feed(), on the ui thread.
// shortcut: a call made while the link is down is dropped; queueing them waits for the reconnect work
class CoreClient : public Thread::Link {
public:
    using Send = std::function<void(const std::string& line)>;
    using Done = std::function<void(const nlohmann::json& result, const nlohmann::json& error)>;

    CoreClient(Store::Data& data, Send send) : data_(data), send_(std::move(send)) {}

    void start();                       // hello, then subscribe (resuming what it has)
    void feed(const std::string& line); // one line from the core
    void lost() {                       // the transport dropped: threads stay as they are, start() again after reconnecting
        ready_ = false;
        pending_.clear();
    }
    [[nodiscard]] bool ready() const { return ready_; }
    [[nodiscard]] const std::string& coreExe() const { return exe_; } // the binary the core runs, from its hello
    void call(const std::string& thread, const std::string& method, nlohmann::json params) override;
    void request(const std::string& method, nlohmann::json params, Done done = {});
    void setHost(std::string host) { host_ = std::move(host); } // a core on that machine: its threads are that host's here
    // a new thread on the core; `done` gets it once it is in the list
    void create(nlohmann::json params, std::function<void(Thread&)> done);
    [[nodiscard]] Thread* find(const std::string& id) const;

    std::function<void(Thread&)> onCreated;
    std::function<void(Thread&)> onRemoved; // before it is erased
    std::function<void()> onState;          // projects, machines, agents or defaults changed

private:
    void subscribe();
    void applySubscribe(const nlohmann::json& result);
    void applyEvent(const std::string& id, uint64_t seq, const std::string& type, const nlohmann::json& data);
    Thread& ensure(const std::string& id, const nlohmann::json& record);
    void applyState(const nlohmann::json& state);
    void dedupe(Thread& t);

    Store::Data& data_;
    Send send_;
    bool ready_ = false;
    int nextId_ = 1;
    long long nextRequest_ = 1;
    std::string host_;
    std::string instance_;
    std::string exe_;
    std::map<std::string, uint64_t> seq_;
    std::map<std::string, Thread*> byId_;
    std::map<int, Done> pending_;
};

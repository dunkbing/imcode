#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

// the core's per-thread event log and the client's mirror of it. pure: no sockets, no agents.
// a thread has its own sequence; a client that remembers the last one it applied resumes
// with only what it missed, or with a snapshot of that one thread when the ring has moved on.
// shortcut: the ring is in memory, so a resume is valid only for the same `instance`
// (one per core process); a restarted core makes every client take snapshots
namespace CoreLog {
    using json = nlohmann::json;

    struct Event {
        uint64_t seq = 0; // of its thread
        std::string thread, type;
        json data;
    };

    // event types: created {record}, removed {}, record {fields to merge}, items {from, items}
    class Log {
    public:
        explicit Log(std::string instance, size_t ring = 512) : instance_(std::move(instance)), ring_(ring) {}
        [[nodiscard]] const std::string& instance() const { return instance_; }

        Event add(const std::string& thread, std::string type, json data) {
            auto& t = threads_[thread];
            t.events.push_back({++t.seq, thread, std::move(type), std::move(data)});
            if (t.events.size() > ring_) {
                t.events.pop_front();
            }
            return t.events.back();
        }
        [[nodiscard]] uint64_t seq(const std::string& thread) const {
            const auto it = threads_.find(thread);
            return it == threads_.end() ? 0 : it->second.seq;
        }
        // what a client at `since` missed; nullopt when the ring no longer reaches back that far
        [[nodiscard]] std::optional<std::vector<Event>> after(const std::string& thread, uint64_t since) const {
            const auto it = threads_.find(thread);
            if (it == threads_.end()) {
                return since == 0 ? std::optional(std::vector<Event>{}) : std::nullopt;
            }
            const auto& t = it->second;
            if (since > t.seq || (since < t.seq && (t.events.empty() || t.events.front().seq > since + 1))) {
                return std::nullopt;
            }
            std::vector<Event> out;
            for (const auto& e : t.events) {
                if (e.seq > since) {
                    out.push_back(e);
                }
            }
            return out;
        }
        void forget(const std::string& thread) { threads_.erase(thread); }

    private:
        struct PerThread {
            uint64_t seq = 0;
            std::deque<Event> events;
        };
        std::string instance_;
        size_t ring_;
        std::map<std::string, PerThread> threads_;
    };

    // the first index where the transcript differs, and everything from there: a streamed
    // reply changes only the last item, a replaced history changes from its first. nullopt = same
    struct ItemsChange {
        size_t from = 0;
        std::vector<json> items;
    };
    inline std::optional<ItemsChange> diffItems(const std::vector<json>& before, const std::vector<json>& now) {
        size_t i = 0;
        while (i < before.size() && i < now.size() && before[i] == now[i]) {
            ++i;
        }
        if (i == before.size() && i == now.size()) {
            return std::nullopt;
        }
        return ItemsChange{i, std::vector<json>(now.begin() + static_cast<std::ptrdiff_t>(i), now.end())};
    }

    // what a client holds of the threads it watches
    struct ThreadState {
        json record = json::object();
        std::vector<json> items;
        uint64_t seq = 0;
    };
    class Mirror {
    public:
        std::string instance;
        std::map<std::string, ThreadState> threads;

        void snapshot(const std::string& thread, json record, std::vector<json> items, uint64_t seq) {
            threads[thread] = {std::move(record), std::move(items), seq};
        }
        // false: a gap (or an unknown thread), the caller asks for a snapshot of it
        bool apply(const Event& e) {
            if (e.type == "created") {
                threads[e.thread] = {e.data.value("record", json::object()), {}, e.seq};
                return true;
            }
            const auto it = threads.find(e.thread);
            if (it == threads.end() || e.seq != it->second.seq + 1) {
                return false;
            }
            auto& t = it->second;
            t.seq = e.seq;
            if (e.type == "removed") {
                threads.erase(it);
            } else if (e.type == "record") {
                t.record.update(e.data);
            } else if (e.type == "items") {
                const size_t from = std::min<size_t>(e.data.value("from", 0), t.items.size());
                t.items.resize(from);
                for (const auto& item : e.data.value("items", json::array())) {
                    t.items.push_back(item);
                }
            }
            return true;
        }
    };
} // namespace CoreLog

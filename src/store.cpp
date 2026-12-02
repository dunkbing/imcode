#include "trace.hpp"
#include "store.hpp"

#include <algorithm>
#include <fstream>

using json = nlohmann::json;

namespace Store {

    namespace {
        json readFile(const std::filesystem::path& file) {
            std::ifstream in(file);
            return json::parse(in, nullptr, false); // a broken file is an empty one
        }

        // written beside and renamed: a crash mid-write must not lose the file
        void writeAtomic(const std::filesystem::path& file, const json& root) {
            const auto tmp = std::filesystem::path(file).concat(".tmp");
            std::ofstream(tmp) << root.dump(2) << "\n";
            std::error_code ec;
            std::filesystem::rename(tmp, file, ec);
        }

        // what a file holds that this build knows, laid over `out`: the state file, the settings
        // file, or the older single file (all keys in one)
        void read(const json& root, Data& out) {
            if (!root.is_object()) {
                return;
            }
            auto addProject = [&](Project p) {
                if (!p.cwd.empty() && std::ranges::find(out.projects, p) == out.projects.end()) {
                    out.projects.push_back(std::move(p));
                }
            };
            auto take = [&](const char* key, auto& field) {
                if (root.contains(key)) {
                    field = root.value(key, field);
                }
            };
            take("onboarded", out.onboarded);
            take("agents", out.agents);
            take("last", out.lastSession);
            if (root.contains("filterHost") || root.contains("filterCwd")) {
                out.filter = {root.value("filterHost", ""), root.value("filterCwd", "")};
            }
            take("filters", out.filters);
            take("expanded", out.expanded);
            take("picks", out.picks);
            take("lastAgent", out.lastAgent);
            if (!out.filter.cwd.empty() && !out.filters.contains(out.filter.host)) {
                out.filters[out.filter.host] = out.filter.cwd; // from before the filter was kept per machine
            }
            take("theme", out.theme);
            take("sidebarHidden", out.sidebarHidden);
            take("notifyAnswer", out.notifyAnswer);
            take("notifyFinished", out.notifyFinished);
            take("notifyOthers", out.notifyOthers);
            take("keepRunning", out.keepRunning);
            take("keepWorking", out.keepWorking);
            if (root.contains("window")) {
                out.window = root.value("window", std::vector<int>{});
                if (out.window.size() != 4) {
                    out.window.clear();
                }
            }
            take("machines", out.machines);
            take("machine", out.machine);
            take("allMachines", out.allMachines);
            take("importAsked", out.importAsked);
            take("defaults", out.defaults);
            if (const auto layout = root.value("layout", std::vector<float>{}); layout.size() == 4) {
                out.sidebarWidth = layout[0];
                out.filesWidth = layout[1] > 1 ? layout[1] : 0; // older builds kept shares (0..1) here
                out.treeWidth = layout[2];
                out.terminalHeight = layout[3] > 1 ? layout[3] : out.terminalHeight;
            }
            for (const auto& row : root.value("projects", json::array())) {
                addProject({row.value("host", ""), row.value("cwd", "")});
            }
            const json cached = root.value("options", json::object()); // a named value: items() of a temporary dangles
            for (const auto& [key, options] : cached.items()) {
                Thread::optionCache()[key] = acp::configOptionsFromJson(options); // before the threads: they start from it
            }
            for (const auto& row : root.value("threads", json::array())) {
                if (row.value("title", "").empty() && (row.value("session", "").empty() || row.value("updated", 0LL) == 0)) {
                    continue; // a draft nothing was sent in: not kept (the agent never saved its session)
                }
                auto thread = std::make_unique<Thread>(row.value("cwd", ""), row.value("agent", ""), row.value("host", ""));
                thread->title = row.value("title", "");
                thread->sessionId = row.value("session", "");
                thread->root = row.value("root", "");
                thread->meta = row.value("meta", json());
                thread->renamed = row.value("renamed", false);
                thread->archived = row.value("archived", false);
                thread->pinnedAt = row.value("pinned", 0LL);
                thread->updatedAt = row.value("updated", 0LL);
                thread->ownWriteAt = row.value("own", 0LL);
                addProject({thread->host, thread->projectDir()}); // a thread is never without its folder
                if (!thread->sessionId.empty()) { // identity is (host, session): a repeat folds into the first, keeping pin, title, flags, the later times
                    const auto same = std::ranges::find_if(out.threads, [&](const auto& t) { return t->sessionId == thread->sessionId && t->host == thread->host; });
                    if (same != out.threads.end()) {
                        Thread& kept = **same;
                        trace::event("thread.dedupe", std::format("kept={} dropped={} session={} reason=load", kept.title, thread->title, thread->sessionId));
                        kept.pinnedAt = std::max(kept.pinnedAt, thread->pinnedAt);
                        kept.updatedAt = std::max(kept.updatedAt, thread->updatedAt);
                        kept.ownWriteAt = std::max(kept.ownWriteAt, thread->ownWriteAt);
                        kept.renamed = kept.renamed || thread->renamed;
                        kept.archived = kept.archived && thread->archived;
                        if (kept.title.empty()) {
                            kept.title = thread->title;
                        }
                        continue;
                    }
                }
                out.threads.push_back(std::move(thread));
            }
        }
    } // namespace

    std::vector<int> loadWindow(const std::filesystem::path& dir) {
        json root = readFile(dir / "settings.json");
        auto rect = root.is_object() ? root.value("window", std::vector<int>{}) : std::vector<int>{};
        rect.resize(rect.size() == 4 ? 4 : 0);
        return rect;
    }

    Data load(const std::filesystem::path& dir) {
        trace::Span traced_("store.load", dir.filename().string(), 0);
        Data out;
        read(readFile(dir / "settings.json"), out); // first: the state's threads are made last, from their own file
        read(readFile(dir / "state.json"), out);
        return out;
    }

    void saveState(const std::filesystem::path& dir, const Data& data) {
        trace::Span traced_("store.save", std::format("threads={}", data.threads.size()), 3);
        json projects = json::array();
        for (const auto& p : data.projects) {
            projects.push_back({{"host", p.host}, {"cwd", p.cwd}});
        }
        json threads = json::array();
        for (const auto& t : data.threads) {
            if (t->title.empty() && t->items.empty() && (t->sessionId.empty() || t->updatedAt == 0)) {
                continue; // a draft: kept once something is sent
            }
            threads.push_back({{"cwd", t->cwd},
                               {"agent", t->agentId},
                               {"host", t->host},
                               {"title", t->title},
                               {"session", t->sessionId},
                               {"root", t->root},
                               {"meta", t->meta},
                               {"renamed", t->renamed},
                               {"archived", t->archived},
                               {"pinned", t->pinnedAt},
                               {"updated", t->updatedAt},
                               {"own", t->ownWriteAt}});
        }
        json options = json::object();
        for (const auto& [key, list] : Thread::optionCache()) {
            options[key] = acp::configOptionsToJson(list);
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        writeAtomic(dir / "state.json", json{{"agents", data.agents},
                                              {"machines", data.machines},
                                              {"importAsked", data.importAsked},
                                              {"defaults", data.defaults},
                                              {"options", options},
                                              {"projects", projects},
                                              {"threads", threads}});
    }

    void saveSettings(const std::filesystem::path& dir, const Data& data) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        writeAtomic(dir / "settings.json", json{{"onboarded", data.onboarded},
                                                 {"last", data.lastSession},
                                                 {"filterHost", data.filter.host},
                                                 {"filterCwd", data.filter.cwd},
                                                 {"filters", data.filters},
                                                 {"expanded", data.expanded},
                                                 {"picks", data.picks},
                                                 {"lastAgent", data.lastAgent},
                                                 {"machine", data.machine},
                                                 {"allMachines", data.allMachines},
                                                 {"theme", data.theme},
                                                 {"sidebarHidden", data.sidebarHidden},
                                                 {"notifyAnswer", data.notifyAnswer},
                                                 {"notifyFinished", data.notifyFinished},
                                                 {"notifyOthers", data.notifyOthers},
                                                 {"keepRunning", data.keepRunning},
                                                 {"keepWorking", data.keepWorking},
                                                 {"window", data.window},
                                                 {"layout", {data.sidebarWidth, data.filesWidth, data.treeWidth, data.terminalHeight}}});
    }

    void save(const std::filesystem::path& dir, const Data& data) {
        saveState(dir, data);
        saveSettings(dir, data);
    }

} // namespace Store

namespace Store {
    nlohmann::json stateJson(const Data& data) {
        nlohmann::json projects = nlohmann::json::array();
        for (const auto& p : data.projects) {
            projects.push_back({{"host", p.host}, {"cwd", p.cwd}});
        }
        return {{"agents", data.agents}, {"machines", data.machines}, {"importAsked", data.importAsked}, {"defaults", data.defaults}, {"projects", projects}};
    }
} // namespace Store

#include "trace.hpp"
#include "store.hpp"

#include <algorithm>
#include <fstream>

using json = nlohmann::json;

namespace Store {

    std::vector<int> loadWindow(const std::filesystem::path& file) {
        std::ifstream in(file);
        const json root = json::parse(in, nullptr, false);
        auto rect = root.is_object() ? root.value("window", std::vector<int>{}) : std::vector<int>{};
        rect.resize(rect.size() == 4 ? 4 : 0);
        return rect;
    }

    Data load(const std::filesystem::path& file) {
        trace::Span traced_("store.load", file.filename().string(), 0);
        Data out;
        std::ifstream in(file);
        const json root = json::parse(in, nullptr, false); // a broken file is an empty list
        if (!root.is_object()) {
            return out;
        }
        auto addProject = [&](Project p) {
            if (!p.cwd.empty() && std::ranges::find(out.projects, p) == out.projects.end()) {
                out.projects.push_back(std::move(p));
            }
        };
        out.onboarded = root.value("onboarded", false);
        out.agents = root.value("agents", std::vector<std::string>{});
        out.lastSession = root.value("last", "");
        out.filter = {root.value("filterHost", ""), root.value("filterCwd", "")};
        out.filters = root.value("filters", std::map<std::string, std::string>{});
        out.lastAgent = root.value("lastAgent", "");
        if (!out.filter.cwd.empty() && !out.filters.contains(out.filter.host)) {
            out.filters[out.filter.host] = out.filter.cwd; // from before the filter was kept per machine
        }
        out.theme = root.value("theme", out.theme);
        out.sidebarHidden = root.value("sidebarHidden", false);
        out.notifyAnswer = root.value("notifyAnswer", true);
        out.notifyFinished = root.value("notifyFinished", true);
        out.notifyOthers = root.value("notifyOthers", true);
        out.keepRunning = root.value("keepRunning", true);
        out.window = root.value("window", std::vector<int>{});
        if (out.window.size() != 4) {
            out.window.clear();
        }
        out.machines = root.value("machines", std::vector<std::string>{});
        out.machine = root.value("machine", "");
        out.importAsked = root.value("importAsked", std::vector<std::string>{});
        out.defaults = root.value("defaults", out.defaults);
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
            auto thread = std::make_unique<Thread>(row.value("cwd", ""), row.value("agent", ""),
                                                   row.value("host", ""));
            thread->title = row.value("title", "");
            thread->sessionId = row.value("session", "");
            thread->root = row.value("root", "");
            thread->renamed = row.value("renamed", false);
            thread->archived = row.value("archived", false);
            thread->pinnedAt = row.value("pinned", 0LL);
            thread->updatedAt = row.value("updated", 0LL);
            thread->ownWriteAt = row.value("own", 0LL);
            addProject({thread->host, thread->projectDir()}); // a thread is never without its folder
            out.threads.push_back(std::move(thread));
        }
        return out;
    }

    void save(const std::filesystem::path& file, const Data& data) {
        trace::Span traced_("store.save", std::format("threads={}", data.threads.size()), 3);
        json projects = json::array();
        for (const auto& p : data.projects) {
            projects.push_back({{"host", p.host}, {"cwd", p.cwd}});
        }
        json threads = json::array();
        for (const auto& t : data.threads) {
            threads.push_back({{"cwd", t->cwd},
                               {"agent", t->agentId},
                               {"host", t->host},
                               {"title", t->title},
                               {"session", t->sessionId},
                               {"root", t->root},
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
        // written beside and renamed: a crash mid-write must not lose the list
        const auto tmp = std::filesystem::path(file).concat(".tmp");
        std::ofstream(tmp) << json{{"onboarded", data.onboarded},
                                   {"agents", data.agents},
                                   {"last", data.lastSession},
                                   {"filterHost", data.filter.host},
                                   {"filterCwd", data.filter.cwd},
                                   {"filters", data.filters},
                                   {"lastAgent", data.lastAgent},
                                   {"theme", data.theme},
                                   {"sidebarHidden", data.sidebarHidden},
                                   {"notifyAnswer", data.notifyAnswer},
                                   {"notifyFinished", data.notifyFinished},
                                   {"notifyOthers", data.notifyOthers},
                                   {"keepRunning", data.keepRunning},
                                   {"window", data.window},
                                   {"machines", data.machines},
                                   {"machine", data.machine},
                                   {"importAsked", data.importAsked},
                                   {"defaults", data.defaults},
                                   {"layout", {data.sidebarWidth, data.filesWidth, data.treeWidth, data.terminalHeight}},
                                   {"options", options},
                                   {"projects", projects},
                                   {"threads", threads}}.dump(2) << "\n";
        std::error_code ec;
        std::filesystem::rename(tmp, file, ec);
    }

} // namespace Store

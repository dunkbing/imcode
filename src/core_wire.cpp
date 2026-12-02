#include "core_wire.hpp"

using json = nlohmann::json;

namespace CoreWire {

    json toJson(const Item& item) {
        json j{{"kind", static_cast<int>(item.kind)}, {"text", item.text}};
        // only what is set, so a streamed message stays small on the wire
        auto set = [&](const char* key, auto&& value, bool present) {
            if (present) {
                j[key] = value;
            }
        };
        set("files", item.files, !item.files.empty());
        set("toolId", item.toolId, !item.toolId.empty());
        set("toolTitle", item.toolTitle, !item.toolTitle.empty());
        set("toolStatus", item.toolStatus, !item.toolStatus.empty());
        set("toolOutput", item.toolOutput, !item.toolOutput.empty());
        set("toolPath", item.toolPath, !item.toolPath.empty());
        if (!item.changes.empty()) {
            json changes = json::array();
            for (const auto& c : item.changes) {
                json lines = json::array();
                for (const auto& l : c.lines) {
                    lines.push_back({std::string(1, l.kind), l.text});
                }
                changes.push_back({{"path", c.path}, {"lines", lines}, {"added", c.added}, {"removed", c.removed}});
            }
            j["changes"] = changes;
        }
        if (!item.plan.empty()) {
            json plan = json::array();
            for (const auto& e : item.plan) {
                plan.push_back(e.toJson());
            }
            j["plan"] = plan;
        }
        if (item.kind == Item::Kind::Permission) {
            json options = json::array();
            for (const auto& o : item.permission.options) {
                options.push_back(o.toJson());
            }
            j["permission"] = {{"title", item.permission.title}, {"options", options}, {"rpc", item.permission.rpcId.dump()}};
        }
        if (!item.authMethods.empty()) {
            json methods = json::array();
            for (const auto& m : item.authMethods) {
                methods.push_back(m.toJson());
            }
            j["authMethods"] = methods;
        }
        set("answered", true, item.answered);
        set("choice", item.choice, !item.choice.empty());
        set("terminalSignIn", true, item.terminalSignIn);
        set("resumeChoice", true, item.resumeChoice);
        set("details", item.details, !item.details.empty());
        set("loadEarlier", true, item.loadEarlier);
        if (!item.treeFrom.empty() || !item.treeTo.empty()) {
            j["turn"] = {{"from", item.treeFrom}, {"to", item.treeTo}, {"files", item.filesChanged},
                         {"added", item.linesAdded}, {"removed", item.linesRemoved}};
        }
        return j;
    }

    Item itemFromJson(const json& j) {
        Item item;
        item.kind = static_cast<Item::Kind>(j.value("kind", 0));
        item.text = j.value("text", "");
        item.files = j.value("files", std::vector<std::string>{});
        item.toolId = j.value("toolId", "");
        item.toolTitle = j.value("toolTitle", "");
        item.toolStatus = j.value("toolStatus", "");
        item.toolOutput = j.value("toolOutput", "");
        item.toolPath = j.value("toolPath", "");
        for (const auto& c : j.value("changes", json::array())) {
            Item::Change change{.path = c.value("path", ""), .added = c.value("added", 0), .removed = c.value("removed", 0)};
            for (const auto& l : c.value("lines", json::array())) {
                const std::string kind = l.at(0).get<std::string>();
                change.lines.push_back({kind.empty() ? ' ' : kind[0], l.at(1).get<std::string>()});
            }
            item.changes.push_back(std::move(change));
        }
        for (const auto& e : j.value("plan", json::array())) {
            item.plan.push_back(AcpPlanEntry::fromJson(e));
        }
        if (j.contains("permission")) {
            item.permission.title = j["permission"].value("title", "");
            item.permission.rpcId = json::parse(j["permission"].value("rpc", "null"), nullptr, false);
            for (const auto& o : j["permission"].value("options", json::array())) {
                item.permission.options.push_back(AcpPermissionOption::fromJson(o));
            }
        }
        for (const auto& m : j.value("authMethods", json::array())) {
            item.authMethods.push_back(acp::AuthMethod::fromJson(m));
        }
        item.answered = j.value("answered", false);
        item.choice = j.value("choice", "");
        item.terminalSignIn = j.value("terminalSignIn", false);
        item.resumeChoice = j.value("resumeChoice", false);
        item.details = j.value("details", "");
        item.loadEarlier = j.value("loadEarlier", false);
        if (j.contains("turn")) {
            item.treeFrom = j["turn"].value("from", "");
            item.treeTo = j["turn"].value("to", "");
            item.filesChanged = j["turn"].value("files", 0);
            item.linesAdded = j["turn"].value("added", 0);
            item.linesRemoved = j["turn"].value("removed", 0);
        }
        return item;
    }

} // namespace CoreWire

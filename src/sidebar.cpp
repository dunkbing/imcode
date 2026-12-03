#include "tip.hpp"
#include "app.hpp"
#include "text.hpp"
#include "trace.hpp"
#include "ssh.hpp"

#include "imshell/button.hpp"
#include "imshell/native_menu.hpp"
#include "imshell/components.hpp"
#include "imshell/spinner.hpp"
#include "colors.hpp"
#include <algorithm>
#include <chrono>
#include <format>

using Theme = imshell::Theme;
namespace ui = imshell::ui;

// a search field with the glass drawn inside, the text starting clear of it
static void searchField(const char* id, const char* hint, char* buffer, size_t size, float width) {
    const float icon = ImGui::GetFontSize() + 10;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x + icon, ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(width);
    ImGui::InputTextWithHint(id, hint, buffer, size);
    ImGui::PopStyleVar();
    const ImVec2 min = ImGui::GetItemRectMin();
    ImGui::GetWindowDrawList()->AddText(ImVec2(min.x + ImGui::GetStyle().FramePadding.x, min.y + ImGui::GetStyle().FramePadding.y),
                                        ImGui::GetColorU32(themeColors().subtext0), icon::magnifying_glass());
}

void App::sidebar() {
    const Colors colors = themeColors();
    const float button = ImGui::GetFrameHeight();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    pollConnects();

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + kPanelTopShift); // the panels start higher than the theme's padding
    // the project filter, add project and new thread buttons are in the title bar (sidebarButtons)
    // clear of the divider beside the list
    searchField("##search", "Search", search, sizeof(search), ImGui::GetContentRegionAvail().x - 6);
    ImGui::Spacing();
    const bool phone = TARGET_OS_IPHONE && phoneFont; // the phone list: proportional face, groups by state, no cards
    // threads, newest first; a draft (nothing sent yet) is not listed
    std::vector<int> order;
    int archivedCount = 0;
    for (int i = 0; i < static_cast<int>(data.threads.size()); ++i) {
        const Thread& t = *data.threads[i];
        const std::string query = search;
        const auto found = std::ranges::search(t.title, query, [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
        // the title bar's project focus narrows its own machine; under All machines the other machines stay whole
        const bool focusOn = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size());
        const bool listed = (!phone || t.host == data.machine) && (!focusOn || (data.allMachines && !phone && t.host != data.projects[filterProject].host) ||
                            (t.host == data.projects[filterProject].host &&
                             t.projectDir() == data.projects[filterProject].cwd));
        archivedCount += !t.title.empty() && listed && t.archived;
        if (!t.title.empty() && listed && t.archived == showArchived && (query.empty() || !found.empty())) {
            order.push_back(i);
        }
    }
    // pinned first, oldest pin first (a new message does not move a row); then what waits for the user, then the newest
    std::ranges::stable_sort(order, [&](int a, int b) {
        const Thread& x = *data.threads[a];
        const Thread& y = *data.threads[b];
        if ((x.pinnedAt > 0) != (y.pinnedAt > 0)) {
            return x.pinnedAt > 0;
        }
        if (x.pinnedAt > 0) {
            return x.pinnedAt < y.pinnedAt;
        }
        if (phone && x.needsAnswer() == y.needsAnswer() && x.busy() != y.busy()) {
            return x.busy(); // the groups of the phone list: needs you, working, the rest
        }
        return x.needsAnswer() != y.needsAnswer() ? x.needsAnswer() : x.updatedAt > y.updatedAt;
    });

    int open = -1, remove = -1, toggleArchive = -1, renamed = -1, togglePin = -1;
    static int focusedFor = -1; // the row whose field was given the keyboard
    bool renameFocus = renaming >= 0 && focusedFor != renaming;
    focusedFor = renaming;
    ImGui::BeginChild("threads", ImVec2(0, -(button + ImGui::GetStyle().ItemSpacing.y)));
    const auto groupOf = [](const Thread& u) -> std::string_view {
        return u.pinnedAt ? "Pinned" : u.needsAnswer() ? "Needs you" : u.busy() ? "Working" : "Recent";
    };
    std::string_view lastGroup;
    if (phone) {
        ImGui::PushFont(phoneFont, ImGui::GetStyle().FontSizeBase); // the list's own face, at the app size
    }
    const float line = ImGui::GetTextLineHeight();
    const auto threadRow = [&](int i, bool tree = false) { // tree: under its project, so no project name; two lines
        const Thread& t = *data.threads[i];
        if (phone) {
            // a label over each state group, with its count
            const std::string_view group = groupOf(t);
            if (group != lastGroup) {
                lastGroup = group;
                int count = 0;
                for (const int o : order) {
                    const Thread& u = *data.threads[o];
                    count += groupOf(u) == group;
                }
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 8);
                ImGui::PushFont(phoneBold, 13);
                ImGui::TextColored(group == "Needs you" ? colors.peach : colors.overlay1, "%.*s  %d", static_cast<int>(group.size()), group.data(), count);
                ImGui::PopFont();
            }
        }
        ImGui::PushID(i);
        const ImVec2 at = ImGui::GetCursorPos();
        const float rightGap = TARGET_OS_IPHONE ? 6.0f : Theme::Spacing::L; // the panel's gap on the left, mirrored on the right; the search field's on a phone
        const float width = ImGui::GetContentRegionAvail().x - rightGap;
        const float firstLine = tree ? 0.0f : line + 3; // the project line above the title is left out in the tree
        if (rowButton("##thread", i == current, (tree ? line * 2 + 11 : line * 3 + 14), 0, Round::Row, rightGap)) {
            open = i;
        }
        if (!t.host.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            History::prefetch(t.host, t.agentId, t.cwd, t.sessionId); // a short dwell: the click finds it warm
        }
        const int picked = imshell::NativeContextMenu("##threadMenu", [&] {
            std::vector<imshell::NativeMenuItem> items;
            if (!t.archived) {
                items.push_back({.label = t.pinnedAt ? "Unpin" : "Pin", .id = 1, .icon = t.pinnedAt ? "pin.slash" : "pin"});
            }
            items.push_back({.label = "Rename", .id = 2, .icon = "pencil"});
            items.push_back({.label = t.archived ? "Unarchive" : "Archive", .id = 3, .icon = "archivebox"});
            items.push_back(imshell::NativeMenuItem::Separator());
            items.push_back({.label = "Remove from list", .id = 4});
            if (!t.root.empty()) {
                items.push_back({.label = "Remove with its worktree", .id = 5});
            }
            return items;
        });
        if (picked == 1) {
            togglePin = i;
        } else if (picked == 2) {
            renaming = i;
            renameText = t.title;
        } else if (picked == 3) {
            toggleArchive = i;
        } else if (picked == 4) {
            remove = i;
        } else if (picked == 5) {
            // only when git lets it go: a worktree with uncommitted work stays, and so does the thread
            std::string error;
            // shortcut: blocks the ui for git (and ssh), like making the worktree does
            if (Git::removeWorktree(t.host, t.root, t.cwd, error)) {
                remove = i;
            } else {
                ui::Toast(("The worktree was kept: " + error).c_str(), ui::Tone::Warning, 8);
            }
        }
        const ImVec2 next = ImGui::GetCursorPos();
        // the project and how long ago (the tree: no project line, the time sits on the title's line); the title; where and with which agent
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4));
        const std::string projectName = std::filesystem::path(t.projectDir()).filename().string();
        if (!tree) {
            projectBadge(projectName, 14);
            ImGui::SameLine(0, 6);
            ImGui::TextColored(colors.subtext0, "%s", projectName.c_str());
        }
        const std::string when = ago(t.updatedAt);
        const float whenX = at.x + width - ImGui::CalcTextSize(when.c_str()).x - 14;
        const float whenReserve = tree ? ImGui::CalcTextSize(when.c_str()).x + 14 + (t.pinnedAt ? ImGui::CalcTextSize(icon::thumbtack()).x + 6 : 0) : 0;
        auto drawWhen = [&] {
            if (t.pinnedAt) {
                ImGui::SameLine(whenX - ImGui::CalcTextSize(icon::thumbtack()).x - 6);
                ImGui::TextColored(colors.overlay1, "%s", icon::thumbtack());
            }
            ImGui::SameLine(whenX);
            ImGui::TextColored(colors.overlay1, "%s", when.c_str());
        };
        if (!tree) {
            drawWhen();
        }
        // one state, the most urgent first: waiting for the user, working, errored, finished and not seen yet
        const char* state = t.needsAnswer() ? "needs you"
                            : t.busy()      ? "working"
                            : t.errored     ? "error"
                            : (t.unread && i != current) ? "done"
                                                         : nullptr;
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4 + firstLine));
        if (renaming == i) {
            // the name, edited in place: enter keeps it, escape or a click elsewhere drops it
            ImGui::SetCursorPos(ImVec2(at.x + 4, at.y + firstLine));
            ImGui::SetNextItemWidth(width - 8);
            if (ImGui::IsWindowAppearing() || renameFocus) {
                ImGui::SetKeyboardFocusHere();
                renameFocus = false;
            }
            const bool keep = ui::TextField("##rename", renameText,
                                            {.width = width - 8, .flags = ImGuiInputTextFlags_EnterReturnsTrue |
                                                                          ImGuiInputTextFlags_AutoSelectAll});
            if (keep && !renameText.empty()) {
                renamed = i;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsItemDeactivated()) {
                renaming = -1;
            }
        } else {
            // the title, then the state right after it: a long title is cut so the state fits
            const float badgeWidth = state ? ImGui::CalcTextSize(state).x + 2 * Theme::Spacing::M + 6 : 0;
            std::string title = cut(t.title, 34);
            const float room = width - 16 - badgeWidth - whenReserve;
            if (ImGui::CalcTextSize(title.c_str()).x > room) {
                std::string head = title;
                do {
                    do {
                        head.pop_back();
                    } while (!head.empty() && (static_cast<unsigned char>(head.back()) & 0xC0) == 0x80);
                } while (!head.empty() && ImGui::CalcTextSize((head + "...").c_str()).x > room);
                title = head + "...";
            }
            ImGui::TextUnformatted(title.c_str());
            if (state) {
                ImGui::SameLine(0, 6);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2);
                ui::Badge(state, t.needsAnswer() ? ui::Tone::Warning
                                 : t.busy()      ? ui::Tone::Info
                                 : t.errored     ? ui::Tone::Danger
                                                 : ui::Tone::Success);
            }
            if (tree) {
                ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4));
                drawWhen();
            }
        }
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4 + firstLine + (line + 3)));
        const AcpAgentDef* def = AcpAgents::find(t.agentId);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
        {
            // a dot while this thread's agent process is running (idle ones stay up for a while)
            const ImVec2 dot = ImGui::GetCursorScreenPos();
            const float r = 3;
            if (t.hasAgent()) {
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(dot.x + r, dot.y + ImGui::GetTextLineHeight() * 0.5f), r,
                                                            ImGui::GetColorU32(colors.green));
            }
            ImGui::Dummy(ImVec2(2 * r, ImGui::GetTextLineHeight()));
            if (t.hasAgent() && ImGui::IsItemHovered()) {
                tip("The agent is running on this thread");
            }
            ImGui::SameLine(0, 5);
        }
        // what does not fit before the row's right edge ends in "..."
        const auto fit = [&](std::string text, float room) {
            if (ImGui::CalcTextSize(text.c_str()).x <= room) {
                return text;
            }
            do {
                do {
                    text.pop_back();
                } while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80);
            } while (!text.empty() && ImGui::CalcTextSize((text + "...").c_str()).x > room);
            return text + "...";
        };
        const float rightEdge = at.x + width - 8;
        const float hostMin = t.host.empty() ? 0 : 13 + 36; // the host keeps a few letters when the agent's name is long
        agentIcon(t.agentId, 13);
        ImGui::SameLine(0, 6);
        const std::string agentName = def ? def->name : t.agentId;
        const std::string agentShown = fit(agentName, std::max(30.0f, rightEdge - hostMin - ImGui::GetCursorPosX()));
        ImGui::TextUnformatted(agentShown.c_str());
        if (agentShown != agentName && ImGui::IsItemHovered()) {
            tip("%s", agentName.c_str());
        }
        if (!t.host.empty()) {
            // the host, with a dot: green while the app holds a connection to it
            ImGui::SameLine(0, 8);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float r = 3;
            const bool live = Ssh::connected(t.host);
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + r, at.y + ImGui::GetTextLineHeight() * 0.5f), r,
                                                        ImGui::GetColorU32(live ? colors.green : colors.surface2));
            ImGui::Dummy(ImVec2(2 * r, 0));
            ImGui::SameLine(0, 5);
            const std::string hostShown = fit(t.host, std::max(20.0f, rightEdge - ImGui::GetCursorPosX()));
            ImGui::TextUnformatted(hostShown.c_str());
            if (hostShown != t.host && ImGui::IsItemHovered()) {
                tip("%s", t.host.c_str());
            } else
            if (ImGui::IsItemHovered()) {
                tip(live ? "Connected to %s" : "Not connected to %s: opening the thread connects", t.host.c_str());
            }
        }
        ImGui::PopStyleColor();
        ImGui::SetCursorPos(next);
        if (phone) { // a hairline between rows, inset like the text
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + 8, p.y - 1), ImVec2(p.x + width - 8, p.y - 1), ImGui::GetColorU32(colors.surface0));
        }
        ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
        ImGui::PopID();
    };
    if (phone) {
        for (const int i : order) {
            threadRow(i);
        }
    } else {
        // every machine is a root: its projects, then their threads. a search opens what matches
        if (!expanded("init")) { // first time: this computer and its projects are open
            setExpanded("init", true);
            setExpanded("m:", true);
            for (const auto& p : data.projects) {
                setExpanded("p:" + p.host + "\n" + p.cwd, p.host.empty());
            }
        }
        const bool searching = search[0] != 0;
        const bool forced = searching || showArchived;
        struct Group {
            std::string host, cwd;
            std::vector<int> threads;
            long long latest = 0;
        };
        std::vector<std::string> hosts;
        if (!TARGET_OS_IPHONE) {
            hosts.push_back(""); // this computer, then the machines in the order they were added
        }
        for (const auto& host : machineHosts()) {
            hosts.push_back(host);
        }
        std::vector<Group> groups;
        const auto groupFor = [&](const std::string& host, const std::string& cwd) -> Group& {
            const auto at = std::ranges::find_if(groups, [&](const Group& g) { return g.host == host && g.cwd == cwd; });
            if (at != groups.end()) {
                return *at;
            }
            groups.push_back({host, cwd, {}, 0});
            return groups.back();
        };
        for (const auto& p : data.projects) {
            groupFor(p.host, p.cwd);
        }
        for (const int i : order) { // already filtered and sorted: pinned, waiting, newest
            const Thread& t = *data.threads[i];
            if (std::ranges::find(hosts, t.host) == hosts.end()) {
                hosts.push_back(t.host); // a machine that is in no list any more
            }
            Group& g = groupFor(t.host, t.projectDir());
            g.threads.push_back(i);
            g.latest = std::max(g.latest, t.updatedAt);
        }
        const bool focus = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size()); // the title bar's project button
        const float rowH = line + 12;
        const float rightGap = Theme::Spacing::L;
        // a tree row: chevron, icon, name, and a right column; true when clicked
        const auto treeRow = [&](const std::string& id, bool open, const char* icon, const std::string& name, const std::string& right,
                                 std::function<std::vector<imshell::NativeMenuItem>()> menuItems, std::function<void(int)> onPick, const std::string& badge = {}) { // badge: a project's short mark in the icon's place
            ImGui::PushID(id.c_str());
            const ImVec2 screen = ImGui::GetCursorScreenPos();
            const ImVec2 at = ImGui::GetCursorPos();
            const float width = ImGui::GetContentRegionAvail().x - rightGap;
            const bool clicked = rowButton("##row", false, rowH, 0, Round::Row, rightGap);
            const bool rowHover = ImGui::IsItemHovered();
            if (menuItems) {
                if (const int picked = imshell::NativeContextMenu("##treeMenu", menuItems); picked >= 0) {
                    onPick(picked);
                }
            }
            const ImVec2 next = ImGui::GetCursorPos();
            // the chevron sits at the right, on hover only
            if (rowHover) {
                const float chevron = ImGui::GetStyle().FontSizeBase * 0.78f;
                ImGui::PushFont(nullptr, chevron);
                ImGui::SetCursorPos(ImVec2(at.x + width - 14 - chevron * 0.5f, at.y + 6 + (ImGui::GetStyle().FontSizeBase - chevron) * 0.5f));
                ImGui::TextColored(colors.overlay1, "%s", open ? icon::chevron_down() : icon::chevron_right());
                ImGui::PopFont();
            }
            ImGui::SetCursorPos(ImVec2(at.x + 8 + (badge.empty() ? std::max(0.0f, (16 - ImGui::CalcTextSize(icon).x) * 0.5f) : 1), at.y + 6)); // icons share one column, centred in it
            if (badge.empty()) {
                ImGui::TextColored(colors.subtext0, "%s", icon);
            } else {
                drawProjectBadge(ImGui::GetWindowDrawList(), ImVec2(screen.x + 9, std::floor(screen.y + (rowH - 14) * 0.5f)), badge, 14);
                ImGui::Dummy(ImVec2(14, ImGui::GetTextLineHeight())); // an item for the name to share the line with
            }
            ImGui::SameLine(at.x + 34);
            // a name that does not fit is cut in the middle; the whole of it is the tooltip
            const float room = width - 34 - 36 - ImGui::CalcTextSize(right.c_str()).x;
            std::string shown = name;
            for (size_t keep = name.size(); keep > 4 && ImGui::CalcTextSize(shown.c_str()).x > room;) {
                --keep;
                shown = name.substr(0, (keep + 1) / 2) + "..." + name.substr(name.size() - keep / 2);
            }
            ImGui::TextUnformatted(shown.c_str());
            const bool hovered = ImGui::IsItemHovered() && shown != name;
            if (hovered) {
                tip("%s", name.c_str());
            }
            if (!right.empty()) {
                ImGui::SameLine(at.x + width - 36 - ImGui::CalcTextSize(right.c_str()).x);
                ImGui::TextColored(colors.overlay1, "%s", right.c_str());
            }
            ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
            ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
            ImGui::PopID();
            return std::pair{clicked, ImVec2(screen.x + width - 36, screen.y + rowH * 0.5f)}; // and where the link dot goes
        };
        bool shownAny = false;
        for (const auto& host : hosts) {
            if (!data.allMachines && host != data.machine) {
                continue; // the pill chose one machine: the tree is that machine
            }
            std::vector<const Group*> mine;
            bool any = false;
            for (const auto& g : groups) {
                const bool inFocus = !focus || (data.allMachines && g.host != data.projects[filterProject].host) ||
                                     (g.host == data.projects[filterProject].host && g.cwd == data.projects[filterProject].cwd);
                if (g.host == host && inFocus && (!forced || !g.threads.empty())) {
                    mine.push_back(&g);
                    any |= !g.threads.empty();
                }
            }
            if ((forced && !any) || (focus && mine.empty())) {
                continue;
            }
            shownAny = true;
            std::ranges::stable_sort(mine, [](const Group* a, const Group* b) { return a->latest > b->latest; }); // newest project first
            const std::string mKey = "m:" + host;
            const bool mOpen = forced || expanded(mKey);
            HostLink link = host.empty() ? HostLink{"connected", ""} : hostStatus(host);
            if (!host.empty() && link.state == "connected" && !Ssh::connected(host)) {
                link.state.clear(); // it was, and went away
            }
            const auto machine = treeRow("m" + host, mOpen, host.empty() ? icon::laptop() : icon::server(), host.empty() ? "This computer" : host, "",
                                         [&] {
                                             std::vector<imshell::NativeMenuItem> items{{.label = "Refresh", .id = 1, .icon = "arrow.clockwise"}};
                                             if (!host.empty()) {
                                                 items.push_back({.label = "Reconnect", .id = 2, .icon = "bolt.horizontal"});
                                             }
                                             return items;
                                         },
                                         [&](int picked) {
                                             if (picked == 1) {
                                                 refreshMachine(host);
                                             } else {
                                                 Ssh::drop(host);
                                                 connectMachine(host, "reconnect");
                                             }
                                         });
            if (!host.empty()) { // the link state in a fixed slot at the right
                ImDrawList* draw = ImGui::GetWindowDrawList();
                if (link.state == "connecting") {
                    imshell::SpinnerOverlay(draw, machine.second, 4, 1, ImGui::GetColorU32(colors.overlay1));
                    imshell::requestFrames(std::chrono::milliseconds(100));
                } else {
                    draw->AddCircleFilled(machine.second, 4, ImGui::GetColorU32(link.state == "connected" ? colors.green : link.state == "failed" ? colors.red : colors.surface2));
                }
                if (ImGui::IsMouseHoveringRect(ImVec2(machine.second.x - 10, machine.second.y - 8), ImVec2(machine.second.x + 10, machine.second.y + 8))) {
                    tip("%s", link.state == "connected" ? "Connected" : link.state == "connecting" ? "Connecting..."
                              : link.state == "failed" ? ("Cannot connect: " + link.reason).c_str() : "Not connected: open it to connect");
                }
            }
            if (machine.first && !forced) {
                setExpanded(mKey, !mOpen);
                trace::event("sidebar.expand", std::format("machine={} project=", host.empty() ? "local" : host));
            }
            if (!mOpen) {
                continue;
            }
            // an open machine that is not connected connects, and says so in one row; a failure stays until retried
            if (!host.empty() && link.state != "connected" && !forced) {
                if (link.state.empty()) {
                    connectMachine(host, "expand"); // opened, and not connected: connect (a failure waits for Retry)
                }
                ImGui::Indent(26);
                ImGui::AlignTextToFramePadding();
                if (link.state == "failed") {
                    // one line: the reason is cut to leave room for Retry, the whole of it in the tooltip
                    const float room = ImGui::GetContentRegionAvail().x - rightGap - ImGui::CalcTextSize("Retry").x - 3 * Theme::Spacing::M - 14;
                    std::string reason = link.reason;
                    if (ImGui::CalcTextSize(reason.c_str()).x > room) {
                        do {
                            do {
                                reason.pop_back();
                            } while (!reason.empty() && (static_cast<unsigned char>(reason.back()) & 0xC0) == 0x80);
                        } while (!reason.empty() && ImGui::CalcTextSize((reason + "...").c_str()).x > room);
                        reason += "...";
                    }
                    ImGui::TextColored(colors.red, "%s", reason.c_str());
                    if (ImGui::IsItemHovered()) {
                        tip("%s", link.reason.c_str());
                    }
                    ImGui::SameLine();
                    if (imshell::SmallButton("Retry##retry", imshell::ButtonVariant::Secondary)) {
                        connectMachine(host, "reconnect");
                    }
                } else {
                    imshell::SpinnerOverlay(ImGui::GetWindowDrawList(), ImVec2(ImGui::GetCursorScreenPos().x + 6, ImGui::GetCursorScreenPos().y + line * 0.5f + 2), 4, 1,
                                            ImGui::GetColorU32(colors.overlay1));
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20);
                    ImGui::TextColored(colors.overlay1, "Connecting...");
                }
                ImGui::Unindent(26);
            }
            for (const Group* g : mine) {
                const std::string pKey = "p:" + host + "\n" + g->cwd;
                const bool pOpen = forced || expanded(pKey);
                const std::string name = std::filesystem::path(g->cwd).filename().string();
                const auto project = treeRow("p" + pKey, pOpen, icon::folder(), name.empty() ? g->cwd : name,
                                             g->threads.empty() ? "" : std::to_string(g->threads.size()), nullptr, nullptr, name.empty() ? g->cwd : name);
                if (project.first && !forced) {
                    setExpanded(pKey, !pOpen);
                    trace::event("sidebar.expand", std::format("machine={} project={}", host.empty() ? "local" : host, name));
                }
                if (pOpen) {
                    for (const int i : g->threads) {
                        threadRow(i, true);
                    }
                }
            }
        }
        if (!shownAny && !searching && !showArchived) {
            ImGui::TextColored(colors.overlay1, "%s", "No machines yet");
        }
    }
    if (renamed >= 0) {
        data.threads[renamed]->rename(cut(renameText, 80));
        renaming = -1;
        save();
    }
    if (togglePin >= 0) {
        Thread& t = *data.threads[togglePin];
        t.setPinned(!t.pinnedAt);
        trace::act("thread-pin", std::format("pinned={}", t.pinnedAt > 0));
        save();
    }
    if (toggleArchive >= 0) {
        data.threads[toggleArchive]->setArchived(!data.threads[toggleArchive]->archived); // archiving unpins
        if (toggleArchive == current) {
            current = -1; // out of the list it was opened from
        }
        save();
    }
    if (phone) {
        ImGui::PopFont();
    }
    if (order.empty() && (phone || search[0] || showArchived)) {
        ImGui::TextColored(colors.overlay1, "%s",
                           search[0] ? "Nothing found" : showArchived ? "Nothing archived" : filterProject >= 0 ? "No threads in this project yet"
                                                                            : "No threads yet");
    }
    ImGui::EndChild();

    // the archive: a count at the right of the bottom row; click to list it instead
    if (archivedCount > 0 || showArchived) {
        const std::string label = showArchived ? "Back to threads" : std::format("Archived  {}", archivedCount);
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(label.c_str()).x - 16);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
        if (ImGui::Button(label.c_str())) {
            showArchived = !showArchived;
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x);
    }
    if (imshell::IconButton(icon::gear(), imshell::ButtonVariant::Secondary, ImVec2(button, button))) {
        settingsWant = true;
    }
    if (ImGui::IsItemHovered()) {
        tip("Settings");
    }

    // the working machine: the list shows its threads, new threads start there
    ImGui::SameLine();
    pickOp.check([&](MachineTry r) {
        setHostLink(r.host, r.ok ? "connected" : "failed", r.ok ? "" : r.error.message);
        if (r.host != data.machine) {
            return; // another one was picked meanwhile
        }
        pickError = r.ok ? "" : r.error.message;
        if (r.ok) {
            offerImport(r.host);
        }
        if (r.error.needsSecret) { // the add dialog asks for it
            machineAdding = machineFocus = machineAskSecret = true;
            machineError = r.error.message;
            machineSecret.clear();
            std::snprintf(machineInput, sizeof(machineInput), "%s", r.host.c_str());
        }
    });
    const bool all = !TARGET_OS_IPHONE && data.allMachines; // the pill: every machine in the tree (a phone shows one at a time)
    const bool away = !all && !data.machine.empty();
    // a remote machine's label ends in room for its link dot (7 px gap, 8 px dot), so the pill keeps its width whatever the state
    const std::string machineBase = all ? std::string(icon::label(icon::layer_group(), " All machines").c_str()) : pickOp.isRunning() ? std::string(icon::label(icon::server(), " Connecting...").c_str()) :
        std::string(away ? icon::server() : icon::laptop()) + " " + (away ? cut(data.machine, 30) : std::string("This computer"));
    const std::string machineLabel = away ? machineBase + std::string(static_cast<size_t>(std::ceil(15.0f / ImGui::CalcTextSize(" ").x)), ' ') : machineBase;
    // one width for every state: the longest label (a machine's name with the room for its dot), so switching never moves the bar
    float pillW = ImGui::CalcTextSize(icon::label(icon::layer_group(), " All machines").c_str()).x;
    pillW = std::max(pillW, ImGui::CalcTextSize(icon::label(icon::laptop(), " This computer").c_str()).x + 15.0f);
    pillW = std::max(pillW, ImGui::CalcTextSize(icon::label(icon::server(), " Connecting...").c_str()).x);
    for (const auto& h : machineHosts()) {
        pillW = std::max(pillW, ImGui::CalcTextSize((std::string(icon::label(icon::server(), " ").c_str()) + cut(h, 30)).c_str()).x + 15.0f);
    }
    pillW += ImGui::GetStyle().FramePadding.x * 2;
    if (imshell::Button(machineLabel.c_str(), imshell::ButtonVariant::Secondary, ImVec2(std::min(pillW, std::max(120.0f, ImGui::GetContentRegionAvail().x - 8)), button))) {
        ImGui::OpenPopup("machines");
    }
    const ImVec2 machineMin = ImGui::GetItemRectMin();
    const HostLink machineLink = away ? hostStatus(data.machine) : HostLink{"connected", ""};
    if (away) { // the link state after the name, on the pill's vertical middle
        const ImVec2 max = ImGui::GetItemRectMax();
        const float start = machineMin.x + (max.x - machineMin.x - ImGui::CalcTextSize(machineLabel.c_str()).x) * 0.5f;
        const ImVec2 mid(std::floor(start + ImGui::CalcTextSize(machineBase.c_str()).x + 7 + 4), std::floor((machineMin.y + max.y) * 0.5f));
        if (machineLink.state == "connecting" || pickOp.isRunning()) {
            imshell::SpinnerOverlay(ImGui::GetWindowDrawList(), mid, 4, 1, ImGui::GetColorU32(colors.overlay1));
            imshell::requestFrames(std::chrono::milliseconds(100));
        } else {
            ImGui::GetWindowDrawList()->AddCircleFilled(mid, 4, ImGui::GetColorU32(machineLink.state == "connected" ? colors.green : machineLink.state == "failed" ? colors.red : colors.surface2));
        }
    }
    if (ImGui::IsItemHovered()) {
        tip("%s", all ? "Showing every machine" : machineLink.state == "failed" ? ("Cannot reach " + data.machine + ": " + machineLink.reason + ". Open to retry.").c_str()
                  : pickOp.isRunning() || machineLink.state == "connecting" ? "Connecting..." : "Working machine");
    }
    ImGui::SetNextWindowPos(ImVec2(machineMin.x, machineMin.y - 6), ImGuiCond_Always, ImVec2(0, 1));
    // wide enough for the longest machine name and the columns on the right (Retry, link dot, check); past the window's room
    // a name is cut in the middle, the whole of it in the tooltip
    const float retryW = ImGui::CalcTextSize("Retry").x;
    const float rightCols = retryW + 10 + 20 + 28;
    float nameW = ImGui::CalcTextSize("Add a machine...").x;
    for (const auto& host : machineHosts()) {
        nameW = std::max(nameW, ImGui::CalcTextSize(host.c_str()).x);
    }
    const float scale = TARGET_OS_IPHONE ? 1.2f : 1.0f; // the phone's list is set larger
    ImGui::SetNextWindowSize(ImVec2(std::clamp(16 + 38 + (nameW + rightCols) * scale, TARGET_OS_IPHONE ? 320.0f : 260.0f, std::max(260.0f, std::min(560.0f, ImGui::GetIO().DisplaySize.x - 16))), 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    const bool choosing = ImGui::BeginPopup("machines");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (choosing) {
        if (TARGET_OS_IPHONE) {
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f); // a larger list for a finger
        }
        const float line = ImGui::GetTextLineHeight();
        // one row: a server icon, the name, its link state in a fixed column (grey idle, spinner connecting, green connected,
        // red failed with Retry; the reason on hover), a check on the working one. clicking a failed one tries it again
        auto row = [&](const std::string& id, const char* icon, const std::string& name, bool chosen, const char* host = nullptr) {
            const ImVec2 screen = ImGui::GetCursorScreenPos();
            const ImVec2 at = ImGui::GetCursorPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const bool clicked = rowButton(("##m" + id).c_str(), chosen, line + 12);
            const ImVec2 next = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 6));
            ImGui::TextColored(colors.subtext0, "%s", icon);
            ImGui::SameLine(at.x + 38);
            const float nameRoom = width - 38 - rightCols * scale;
            std::string shown = name;
            for (size_t keep = name.size(); keep > 4 && ImGui::CalcTextSize(shown.c_str()).x > nameRoom;) {
                --keep;
                shown = name.substr(0, (keep + 1) / 2) + "..." + name.substr(name.size() - keep / 2);
            }
            ImGui::TextUnformatted(shown.c_str());
            if (host) {
                const HostLink link = hostStatus(host);
                const ImVec2 mid(screen.x + width - 38, screen.y + (line + 12) * 0.5f);
                ImDrawList* draw = ImGui::GetWindowDrawList();
                if (link.state == "connecting") {
                    imshell::SpinnerOverlay(draw, mid, 4, 1, ImGui::GetColorU32(colors.overlay1));
                    imshell::requestFrames(std::chrono::milliseconds(100));
                } else {
                    draw->AddCircleFilled(mid, 4, ImGui::GetColorU32(link.state == "connected" ? colors.green : link.state == "failed" ? colors.red : colors.surface2));
                }
                if (link.state == "failed") {
                    const float w = ImGui::CalcTextSize("Retry").x;
                    draw->AddText(ImVec2(mid.x - 10 - w, screen.y + 6), ImGui::GetColorU32(colors.red), "Retry");
                }
                if (ImGui::IsMouseHoveringRect(screen, ImVec2(screen.x + width, screen.y + line + 12))) {
                    tip("%s", (name + ": " + std::string(link.state == "connected" ? "Connected" : link.state == "connecting" ? "Connecting..." : link.state == "failed" ? ("Failed: " + link.reason + ". Click to retry.").c_str() : "Not connected yet: click to connect")).c_str());
                }
            }
            if (chosen) {
                ImGui::SetCursorPos(ImVec2(at.x + width - 24, at.y + 6));
                ImGui::TextColored(colors.blue, "%s", icon::check());
            }
            ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
            ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
            return clicked;
        };
        if (!TARGET_OS_IPHONE && row("all", icon::layer_group(), "All machines", all)) {
            showMachines(true, data.machine);
            ImGui::CloseCurrentPopup();
        }
        if (!TARGET_OS_IPHONE && row("local", icon::laptop(), "This computer", !all && !away)) { // a phone has no local projects
            showMachines(false, "");
            ImGui::CloseCurrentPopup();
        }
        for (const auto& host : machineHosts()) {
            if (row("h" + host, icon::server(), host, !all && host == data.machine, host.c_str())) {
                showMachines(false, host);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::Separator();
        if (row("add", icon::plus(), "Add a machine...", false)) {
            machineAdding = machineFocus = true;
            machineError.clear();
            machineAskSecret = false;
            machineSecret.clear();
            machineTrying.clear();
            machineInput[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        if (TARGET_OS_IPHONE) {
            ImGui::PopFont();
        }
        ImGui::EndPopup();
    }
    if (!pickError.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(colors.red, "%s", icon::triangle_exclamation());
        if (ImGui::IsItemHovered()) {
            tip("%s", pickError.c_str());
        }
    }

    if (remove >= 0) {
        if (client) { // the core removes it and tells every window
            data.threads[remove]->requestRemove();
            remove = -1;
        } else {
            forgetThread(data.threads[remove].get());
            data.threads.erase(data.threads.begin() + remove); // stops its agent
            save();
        }
    } else if (open >= 0) {
        select(open);
    }
}

std::vector<std::string> App::machineHosts() const {
    std::vector<std::string> hosts = data.machines;
    for (const auto& project : data.projects) {
        if (!project.host.empty() && std::ranges::find(hosts, project.host) == hosts.end()) {
            hosts.push_back(project.host);
        }
    }
    return hosts;
}

int App::projectOn(const std::string& host) const {
    const auto at = std::ranges::find(data.projects, host, &Store::Project::host);
    return at == data.projects.end() ? -1 : static_cast<int>(at - data.projects.begin());
}

void App::setFilter(int index, const char* via, bool remember) {
    const bool on = index >= 0 && index < static_cast<int>(data.projects.size());
    filterProject = on ? index : -1;
    data.filter = on ? data.projects[index] : Store::Project{};
    if (remember) {
        data.filters[data.machine] = on ? data.projects[index].cwd : "";
    }
    trace::act("project-filter", std::format("machine={} project={} via={}", data.machine.empty() ? "local" : data.machine,
                                              on ? std::filesystem::path(data.projects[index].cwd).filename().string() : "all", via));
}

void App::filterForMachine(const std::string& host, const Store::Project& carry) {
    const auto find = [&](const std::string& cwd) {
        for (int i = 0; i < static_cast<int>(data.projects.size()); ++i) {
            if (data.projects[i].host == host && data.projects[i].cwd == cwd) {
                return i;
            }
        }
        return -1;
    };
    if (const auto kept = data.filters.find(host); kept != data.filters.end()) {
        const int at = kept->second.empty() ? -1 : find(kept->second);
        if (!kept->second.empty() && at < 0) {
            data.filters.erase(kept); // the project is gone from that machine: back to all, quietly
        }
        setFilter(at, "restore", false);
        return;
    }
    // nothing kept there yet: the project being filtered to, when the new machine has it (same name, or same path)
    int at = carry.cwd.empty() ? -1 : find(carry.cwd);
    const std::string name = std::filesystem::path(carry.cwd).filename().string();
    for (int i = 0; at < 0 && !carry.cwd.empty() && i < static_cast<int>(data.projects.size()); ++i) {
        if (data.projects[i].host == host && std::filesystem::path(data.projects[i].cwd).filename() == name) {
            at = i;
        }
    }
    setFilter(at, "switch", at >= 0);
}

// the pill's choice: the tree and the pill read the same two fields, so they always agree
void App::showMachines(bool all, const std::string& host) {
    data.allMachines = all;
    trace::event("sidebar.filter", std::format("host={}", all ? "all" : host.empty() ? "local" : host));
    if (all) {
        save();
        return;
    }
    setExpanded("m:" + host, true); // the machine alone: its node is open
    selectMachine(host);
}

void App::selectMachine(const std::string& host) {
    pickError.clear();
    const Store::Project carry = data.filter; // the filter of the machine being left
    data.machine = host;
    filterForMachine(host, carry);
    project = filterProject >= 0 ? filterProject : projectOn(host); // -1: new threads ask for a folder there
    save();
    if (!host.empty() && !Ssh::connected(host) && !pickOp.isRunning()) {
        setHostLink(host, "connecting");
        pickOp.start([host] {
            MachineTry out{.host = host};
            out.ok = Ssh::session(host, "", out.error) != nullptr;
            return out;
        });
    }
}

// a flat button for the title bar: room around the icon, filled while what it opens is open
bool App::barButton(const char* icon, bool on, bool hideIcon, float width) {
    const Colors colors = themeColors();
    ImGui::PushStyleColor(ImGuiCol_Button, on ? colors.surface1 : ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface0);
    ImGui::PushStyleColor(ImGuiCol_Text, hideIcon ? ImVec4(0, 0, 0, 0) : on ? colors.text : colors.subtext0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Round::Row);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    const bool pressed = ImGui::Button(icon, width > 0 ? ImVec2(width, barButtonSize().y) : barButtonSize());
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    return pressed;
}

// the sidebar glyph (the icon font has none): a rounded window with a divider near the left, the left pane filled while shown
bool App::sidebarToggle(bool shown) {
    const Colors colors = themeColors();
    const bool pressed = barButton("##sidebar-toggle", false, true);
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    const float grow = barButtonSize().x / 30;
    const ImVec2 size(16 * grow, 13 * grow); // the glyph grows with its button
    const ImVec2 from(std::floor((min.x + max.x - size.x) * 0.5f) + 0.5f, std::floor((min.y + max.y - size.y) * 0.5f) + 0.5f);
    const ImVec2 to(from.x + size.x, from.y + size.y);
    const ImU32 ink = ImGui::GetColorU32(shown || ImGui::IsItemHovered() ? colors.text : colors.subtext0);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float divider = from.x + 5.5f;
    if (shown) {
        draw->AddRectFilled(from, ImVec2(divider, to.y), ink, 3, ImDrawFlags_RoundCornersLeft);
    }
    draw->AddRect(from, to, ink, 3, 0, 1.3f);
    draw->AddLine(ImVec2(divider, from.y), ImVec2(divider, to.y), ink, 1.3f);
    return pressed;
}

// project filter, add project and new thread: drawn in the title bar, so they stay when the list is hidden
void App::sidebarButtons() {
    const Colors colors = themeColors();
    const bool picked = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size());
    const bool openFilter = barButton(icon::bars_staggered(), picked, picked);
    if (picked) {
        const float mark = 14;
        const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
        drawProjectBadge(ImGui::GetWindowDrawList(),
                         ImVec2(std::floor((min.x + max.x - mark) * 0.5f), std::floor((min.y + max.y - mark) * 0.5f)),
                         std::filesystem::path(data.projects[filterProject].cwd).filename().string(), mark);
    }
    if (openFilter) {
        projectSearch[0] = 0;
        ImGui::OpenPopup("filter");
    }
    if (ImGui::IsItemHovered()) {
        tip("%s", filterProject >= 0 && filterProject < static_cast<int>(data.projects.size())
                                    ? std::filesystem::path(data.projects[filterProject].cwd).filename().string().c_str()
                                    : "All projects");
    }
    // under its button, left edges aligned
    const float popupWidth = std::min(300.0f, ImGui::GetIO().DisplaySize.x - 16); // a phone is narrower than the list
    ImGui::SetNextWindowPos(ImVec2(std::clamp(ImGui::GetItemRectMin().x, 8.0f, ImGui::GetIO().DisplaySize.x - popupWidth - 8), ImGui::GetItemRectMax().y + 6));
    ImGui::SetNextWindowSize(ImVec2(popupWidth, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    const bool filtering = ImGui::BeginPopup("filter");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (filtering) {
        if (ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        searchField("##projects", "Search projects...", projectSearch, sizeof(projectSearch), -FLT_MIN);
        ImGui::Spacing();
        const float line = ImGui::GetTextLineHeight();
        // one row: its mark, its name, a check when it is the one listed
        auto row = [&](int index, const std::string& name) {
            const ImVec2 at = ImGui::GetCursorPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const bool clicked = rowButton(("##p" + std::to_string(index)).c_str(), index == filterProject, line + 12);
            const ImVec2 next = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 6));
            if (index < 0) {
                ImGui::TextColored(colors.subtext0, "%s", icon::folder_open());
            } else {
                projectBadge(name);
            }
            ImGui::SameLine(at.x + 42);
            ImGui::TextUnformatted(name.c_str());
            if (index == filterProject) {
                ImGui::SetCursorPos(ImVec2(at.x + width - 24, at.y + 6));
                ImGui::TextColored(colors.blue, "%s", icon::check());
            }
            ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
            ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
            return clicked;
        };
        const std::string query = projectSearch;
        auto matches = [&](const std::string& name) {
            const auto found = std::ranges::search(name, query, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            });
            return query.empty() || !found.empty();
        };
        if (matches("All projects") && row(-1, "All projects")) {
            setFilter(-1, "click");
            save();
            ImGui::CloseCurrentPopup();
        }
        for (int i = 0; i < static_cast<int>(data.projects.size()); ++i) {
            if (data.projects[i].host != data.machine) {
                continue; // the machine picked at the bottom has its own projects
            }
            const std::string name = std::filesystem::path(data.projects[i].cwd).filename().string();
            if (matches(name) && row(i, name)) {
                setFilter(i, "click");
                save();
                // new threads go there; a thread not yet started moves with it
                if (current < 0 || data.threads[current]->title.empty()) {
                    switchProjectTo = i;
                } else {
                    project = i;
                }
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine(0, 6);
    if (barButton(icon::folder_plus(), false)) {
        paletteOpen();
    }
    if (ImGui::IsItemHovered()) {
        tip("Add project");
    }
    // one New thread button: it opens the agents to start with (the last one used is kept for the other ways in)
    ImGui::SameLine(0, 6);
    if (barButton(icon::pen_to_square(), false)) {
        ImGui::OpenPopup("newAgent");
    }
    if (ImGui::IsItemHovered()) {
        tip("New thread");
    }
    newThreadMenu(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + 6));
}

void App::newThreadMenu(ImVec2 below) {
    const Colors colors = themeColors();
    const float width = std::min(340.0f, ImGui::GetIO().DisplaySize.x - 16);
    ImGui::SetNextWindowPos(ImVec2(std::clamp(below.x, 8.0f, ImGui::GetIO().DisplaySize.x - width - 8), below.y));
    ImGui::SetNextWindowSize(ImVec2(width, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 6));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    const bool open = ImGui::BeginPopup("newAgent");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (!open) {
        return;
    }
    const auto& catalog = AcpAgents::catalog();
    const auto on = agentsOn();
    // up/down move the lit row, enter starts the thread, escape closes: it is the way to a new thread
    static int lit = 0;
    if (ImGui::IsWindowAppearing()) {
        lit = 0;
    }
    const int count = static_cast<int>(on.size());
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        lit = (lit + 1) % count;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        lit = (lit + count - 1) % count;
    }
    const bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
    for (int i = 0; i < count; ++i) {
        const AcpAgentDef* agent = on[i];
        const size_t index = static_cast<size_t>(agent - catalog.data());
        // only this computer is known: an agent that is not set up yet starts a download when it is picked; elsewhere none is known
        const bool missing = data.machine.empty() && scanned && index < scan.ready.size() && !scan.ready[index];
        const float height = ImGui::GetFrameHeight() + 4;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::Selectable(("##a" + agent->id).c_str(), i == lit, ImGuiSelectableFlags_None, ImVec2(0, height));
        if (ImGui::IsItemHovered() && ImGui::GetIO().MouseDelta.x + ImGui::GetIO().MouseDelta.y != 0) {
            lit = i; // the mouse moves the lit row too
        }
        ImDrawList* draw = ImGui::GetWindowDrawList();
        agentIconAt(agent->id, ImVec2(at.x + 6, std::floor(at.y + (height - 16) * 0.5f)), 16);
        const float textY = at.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
        draw->AddText(ImVec2(at.x + 30, textY), ImGui::GetColorU32(missing ? colors.overlay1 : colors.text), agent->name.c_str());
        if (missing) {
            const char* tail = "sets up first";
            draw->AddText(ImVec2(at.x + width - 12 - ImGui::CalcTextSize(tail).x - 6, textY), ImGui::GetColorU32(colors.overlay1), tail);
        }
        if (clicked || (enter && i == lit)) {
            newThread(project, agent->id, "menu");
            ImGui::CloseCurrentPopup();
            break;
        }
    }
    ImGui::EndPopup();
}

bool App::expanded(const std::string& key) const {
    return std::ranges::find(data.expanded, key) != data.expanded.end();
}

void App::setExpanded(const std::string& key, bool on) {
    if (on == expanded(key)) {
        return;
    }
    if (on) {
        data.expanded.push_back(key);
    } else {
        std::erase(data.expanded, key);
    }
    Store::saveSettings(dataDir_, data);
}

void App::connectMachine(const std::string& host, const char* reason) {
    auto& op = connectOps[host];
    if (!op) {
        op = std::make_unique<AcpHost::AsyncOp<MachineTry>>();
    }
    if (host.empty() || op->isRunning()) {
        return;
    }
    trace::event("sidebar.connect", std::format("host={} reason={}", host, reason));
    setHostLink(host, "connecting");
    op->start([host] {
        MachineTry out{.host = host};
        out.ok = Ssh::session(host, "", out.error) != nullptr;
        return out;
    });
}

void App::pollConnects() {
    for (auto& [host, op] : connectOps) {
        op->check([&](MachineTry r) {
            setHostLink(r.host, r.ok ? "connected" : "failed", r.ok ? "" : r.error.message);
            if (r.ok) {
                offerImport(r.host);
            }
            if (r.error.needsSecret) { // the add dialog asks for it
                machineAdding = machineFocus = machineAskSecret = true;
                machineError = r.error.message;
                machineSecret.clear();
                std::snprintf(machineInput, sizeof(machineInput), "%s", r.host.c_str());
            }
        });
        if (op->isRunning()) {
            imshell::requestFrames(std::chrono::milliseconds(100));
        }
    }
}

void App::refreshMachine(const std::string& host) {
    trace::act("machine-refresh", host.empty() ? "local" : host);
    if (host.empty()) {
        if (client && client->ready()) {
            client->start();
        }
    } else if (!Ssh::connected(host)) {
        connectMachine(host, "refresh");
    } else if (RemoteCore* remote = remoteFor(host); remote && remote->ready()) {
        remote->client().start();
    }
}

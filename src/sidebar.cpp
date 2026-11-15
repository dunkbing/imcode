#include "tip.hpp"
#include "app.hpp"
#include "text.hpp"
#include "trace.hpp"
#include "ssh.hpp"

#include "imshell/button.hpp"
#include "imshell/components.hpp"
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
                                        ImGui::GetColorU32(themeColors().subtext0), ICON_FA_MAGNIFYING_GLASS);
}

void App::sidebar() {
    const Colors colors = themeColors();
    const float button = ImGui::GetFrameHeight();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const bool phone = TARGET_OS_IPHONE && phoneFont && ImGui::GetIO().DisplaySize.x < 720; // the phone list is laid out like a drawer

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + kPanelTopShift); // the panels start higher than the theme's padding
    // the project filter, add project and new thread buttons are in the title bar (sidebarButtons)
    // clear of the divider beside the list
    if (!phone) {
        searchField("##search", "Search", search, sizeof(search), ImGui::GetContentRegionAvail().x - 6);
        ImGui::Spacing();
    }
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
        const bool listed = t.host == data.machine && (filterProject < 0 || filterProject >= static_cast<int>(data.projects.size()) ||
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
    const bool anyPinned = !order.empty() && data.threads[order.front()]->pinnedAt > 0;
    static int focusedFor = -1; // the row whose field was given the keyboard
    bool renameFocus = renaming >= 0 && focusedFor != renaming;
    focusedFor = renaming;
    ImGui::BeginChild("threads", ImVec2(0, -((phone ? 54.0f : button) + ImGui::GetStyle().ItemSpacing.y)));
    bool afterPinned = false;
    if (phone) {
        ImGui::PushFont(phoneFont, 15); // the list's own face and size
    }
    const float line = ImGui::GetTextLineHeight();
    // the phone list, laid out like a drawer: big navigation rows, then the recent threads as one icon and one title each
    const auto navRow = [&](const char* id, const char* icon, const std::string& label, const std::string& hint) {
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const ImVec2 at = ImGui::GetCursorPos();
        const float w = ImGui::GetContentRegionAvail().x - 6;
        const bool clicked = rowButton(id, false, 48, 0, Round::Row, 6);
        const ImVec2 next = ImGui::GetCursorPos();
        const float y = at.y + (48 - ImGui::GetTextLineHeight()) * 0.5f;
        ImGui::SetCursorPos(ImVec2(at.x + 14, y));
        ImGui::TextColored(colors.text, "%s", icon);
        ImGui::SetCursorPos(ImVec2(at.x + 52, y));
        ImGui::TextUnformatted(label.c_str());
        if (!hint.empty()) {
            ImGui::SetCursorPos(ImVec2(at.x + w - ImGui::CalcTextSize(hint.c_str()).x - 12, y));
            ImGui::TextColored(colors.overlay1, "%s", hint.c_str());
        }
        ImGui::SetCursorPos(next);
        ImGui::Dummy(ImVec2(0, 0));
        return std::pair{clicked, min};
    };
    if (phone) {
        const bool picked = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size());
        if (navRow("##nav-projects", ICON_FA_FOLDER_OPEN, "Projects",
                   picked ? cut(std::filesystem::path(data.projects[filterProject].cwd).filename().string(), 16) : "All").first) {
            filterWant = true;
        }
        const auto machine = navRow("##nav-machines", ICON_FA_SERVER, "Machines",
                                    pickOp.isRunning() ? "Connecting..." : data.machine.empty() ? "This computer" : cut(data.machine, 16));
        if (machine.first) {
            machinesWant = true;
        }
        machineAnchor = machine.second;
        if ((archivedCount > 0 || showArchived) &&
            navRow("##nav-archive", ICON_FA_BOX_ARCHIVE, showArchived ? "Back to threads" : "Archive", showArchived ? "" : std::to_string(archivedCount)).first) {
            showArchived = !showArchived;
        }
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 14);
        ImGui::PushFont(phoneBold, 13);
        ImGui::TextColored(colors.overlay1, "%s", showArchived ? "Archived" : "Recents");
        ImGui::PopFont();
    }
    for (const int i : order) {
        const Thread& t = *data.threads[i];
        if (!phone && anyPinned && (i == order.front() || (!t.pinnedAt && !afterPinned))) {
            afterPinned = !t.pinnedAt;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + Theme::Spacing::L);
            ImGui::TextColored(colors.overlay0, "%s", t.pinnedAt ? "Pinned" : "Threads");
        }
        ImGui::PushID(i);
        const ImVec2 at = ImGui::GetCursorPos();
        const float rightGap = TARGET_OS_IPHONE ? 6.0f : Theme::Spacing::L; // the panel's gap on the left, mirrored on the right; the search field's on a phone
        const float width = ImGui::GetContentRegionAvail().x - rightGap;
        if (rowButton("##thread", i == current, phone ? 52.0f : line * 3 + 14, 0, Round::Row, rightGap)) {
            open = i;
        }
        if (!t.host.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            History::prefetch(t.host, t.agentId, t.cwd, t.sessionId); // a short dwell: the click finds it warm
        }
        if (ImGui::BeginPopupContextItem("menu")) {
            if (!t.archived && ImGui::MenuItem(t.pinnedAt ? ICON_FA_THUMBTACK "  Unpin" : ICON_FA_THUMBTACK "  Pin")) {
                togglePin = i;
            }
            if (ImGui::MenuItem("Rename")) {
                renaming = i;
                renameText = t.title;
            }
            if (ImGui::MenuItem(t.archived ? "Unarchive" : "Archive")) {
                toggleArchive = i;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Remove from list")) {
                remove = i;
            }
            // only when git lets it go: a worktree with uncommitted work stays, and so does the thread
            if (!t.root.empty() && ImGui::MenuItem("Remove with its worktree")) {
                std::string error;
                // shortcut: blocks the ui for git (and ssh), like making the worktree does
                if (Git::removeWorktree(t.host, t.root, t.cwd, error)) {
                    remove = i;
                } else {
                    ui::Toast(("The worktree was kept: " + error).c_str(), ui::Tone::Warning, 8);
                }
            }
            ImGui::EndPopup();
        }
        const ImVec2 next = ImGui::GetCursorPos();
        if (phone) {
            // an icon (a coloured dot while the thread needs you, works, failed or has news) and the title
            const float y = at.y + (52 - line) * 0.5f;
            const ImU32 dot = ImGui::GetColorU32(t.needsAnswer() ? colors.peach : t.busy() ? colors.blue : t.errored ? colors.red : colors.green);
            const bool lit = t.needsAnswer() || t.busy() || t.errored || (t.unread && i != current);
            ImGui::SetCursorPos(ImVec2(at.x + 14, at.y + 26 - 9));
            if (lit) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 9, p.y + 9), 5, dot);
                ImGui::Dummy(ImVec2(18, 18));
            } else {
                agentIcon(t.agentId, 18);
            }
            if (renaming == i) {
                ImGui::SetCursorPos(ImVec2(at.x + 48, at.y + 8));
                ImGui::SetNextItemWidth(width - 56);
                if (ImGui::IsWindowAppearing() || renameFocus) {
                    ImGui::SetKeyboardFocusHere();
                    renameFocus = false;
                }
                const bool keep = ui::TextField("##rename", renameText,
                                                {.width = width - 56, .flags = ImGuiInputTextFlags_EnterReturnsTrue |
                                                                              ImGuiInputTextFlags_AutoSelectAll});
                if (keep && !renameText.empty()) {
                    renamed = i;
                } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsItemDeactivated()) {
                    renaming = -1;
                }
            } else {
                std::string title = t.title;
                const float room = width - 52 - 12;
                if (ImGui::CalcTextSize(title.c_str()).x > room) {
                    do {
                        do {
                            title.pop_back();
                        } while (!title.empty() && (static_cast<unsigned char>(title.back()) & 0xC0) == 0x80);
                    } while (!title.empty() && ImGui::CalcTextSize((title + "...").c_str()).x > room);
                    title += "...";
                }
                ImGui::SetCursorPos(ImVec2(at.x + 52, y));
                ImGui::TextUnformatted(title.c_str());
            }
        } else {
        // the project and how long ago; the title; where and with which agent
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4));
        const std::string projectName = std::filesystem::path(t.projectDir()).filename().string();
        projectBadge(projectName, 14);
        ImGui::SameLine(0, 6);
        ImGui::TextColored(colors.subtext0, "%s", projectName.c_str());
        const std::string when = ago(t.updatedAt);
        const float whenX = at.x + width - ImGui::CalcTextSize(when.c_str()).x - 8;
        if (t.pinnedAt) {
            ImGui::SameLine(whenX - ImGui::CalcTextSize(ICON_FA_THUMBTACK).x - 6);
            ImGui::TextColored(colors.overlay1, ICON_FA_THUMBTACK);
        }
        ImGui::SameLine(whenX);
        ImGui::TextColored(colors.overlay1, "%s", when.c_str());
        // one state, the most urgent first: waiting for the user, working, errored, finished and not seen yet
        const char* state = t.needsAnswer() ? "needs you"
                            : t.busy()      ? "working"
                            : t.errored     ? "error"
                            : (t.unread && i != current) ? "done"
                                                         : nullptr;
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4 + line + 3));
        if (renaming == i) {
            // the name, edited in place: enter keeps it, escape or a click elsewhere drops it
            ImGui::SetCursorPos(ImVec2(at.x + 4, at.y + line + 3));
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
            const float room = width - 16 - badgeWidth;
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
        }
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4 + 2 * (line + 3)));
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
        agentIcon(t.agentId, 13);
        ImGui::SameLine(0, 6);
        ImGui::TextUnformatted(def ? def->name.c_str() : t.agentId.c_str());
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
            ImGui::TextUnformatted(t.host.c_str());
            if (ImGui::IsItemHovered()) {
                tip(live ? "Connected to %s" : "Not connected to %s: opening the thread connects", t.host.c_str());
            }
        }
        ImGui::PopStyleColor();
        }
        ImGui::SetCursorPos(next);
        ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
        ImGui::PopID();
    }
    if (renamed >= 0) {
        data.threads[renamed]->title = cut(renameText, 80);
        data.threads[renamed]->renamed = true;
        renaming = -1;
        save();
    }
    if (togglePin >= 0) {
        Thread& t = *data.threads[togglePin];
        t.pinnedAt = t.pinnedAt ? 0 : static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                 std::chrono::system_clock::now().time_since_epoch()).count());
        trace::act("thread-pin", std::format("pinned={}", t.pinnedAt > 0));
        save();
    }
    if (toggleArchive >= 0) {
        data.threads[toggleArchive]->archived = !data.threads[toggleArchive]->archived;
        data.threads[toggleArchive]->pinnedAt = 0; // archiving unpins
        if (toggleArchive == current) {
            current = -1; // out of the list it was opened from
        }
        save();
    }
    if (phone) {
        ImGui::PopFont();
    }
    if (order.empty()) {
        ImGui::TextColored(colors.overlay1, "%s",
                           search[0] ? "Nothing found" : showArchived ? "Nothing archived" : filterProject >= 0 ? "No threads in this project yet"
                                                                            : "No threads yet");
    }
    ImGui::EndChild();

    // the archive: a count at the right of the bottom row; click to list it instead
    if (!phone && (archivedCount > 0 || showArchived)) {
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
    if (phone) {
        // the settings circle at the left, the new thread pill at the right
        const float h = 46;
        const float top = ImGui::GetCursorPosY() + 4;
        ImGui::SetCursorPos(ImVec2(ImGui::GetStyle().WindowPadding.x + 6, top));
        ImGui::PushStyleColor(ImGuiCol_Button, colors.surface0);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.text);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, h / 2);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
        if (ImGui::Button(ICON_FA_GEAR "##settings", ImVec2(h, h))) {
            settingsWant = true;
        }
        ImGui::PopStyleColor(2);
        ImGui::PushStyleColor(ImGuiCol_Button, colors.text);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.subtext1);
        ImGui::PushStyleColor(ImGuiCol_Text, imshell::CurrentTheme().background);
        const float pill = 168;
        ImGui::SameLine();
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - pill - 6, top));
        if (ImGui::Button(ICON_FA_PLUS "   New thread", ImVec2(pill, h))) {
            newThread(project);
        }
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar(2);
    } else if (imshell::IconButton(ICON_FA_GEAR, imshell::ButtonVariant::Secondary, ImVec2(button, button))) {
        settingsWant = true;
    }
    if (ImGui::IsItemHovered()) {
        tip("Settings");
    }

    // the working machine: the list shows its threads, new threads start there
    if (!phone) {
        ImGui::SameLine();
    }
    pickOp.check([&](MachineTry r) {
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
    const bool away = !data.machine.empty();
    const std::string machineLabel = pickOp.isRunning() ? std::string(ICON_FA_SERVER " Connecting...") :
        std::string(away ? ICON_FA_SERVER : ICON_FA_LAPTOP) + " " + (away ? cut(data.machine, 30) : std::string("This computer"));
    ImVec2 machineMin = machineAnchor; // the phone's Machines row
    if (phone) {
        if (machinesWant) {
            ImGui::OpenPopup("machines");
            machinesWant = false;
        }
    } else {
        if (imshell::Button(machineLabel.c_str(), imshell::ButtonVariant::Secondary, ImVec2(0, button))) {
            ImGui::OpenPopup("machines");
        }
        machineMin = ImGui::GetItemRectMin();
        if (ImGui::IsItemHovered()) {
            tip(pickOp.isRunning() ? "Connecting..." : "Working machine");
        }
    }
    ImGui::SetNextWindowPos(ImVec2(machineMin.x, machineMin.y - 6), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowSize(ImVec2(260, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    const bool choosing = ImGui::BeginPopup("machines");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (choosing) {
        const float line = ImGui::GetTextLineHeight();
        // one row: a server icon, the name, a dot while connected, a check on the working one
        auto row = [&](const std::string& id, const char* icon, const std::string& name, bool chosen, int dot) {
            const ImVec2 at = ImGui::GetCursorPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const bool clicked = rowButton(("##m" + id).c_str(), chosen, line + 12);
            const ImVec2 next = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 6));
            ImGui::TextColored(colors.subtext0, "%s", icon);
            ImGui::SameLine(at.x + 38);
            ImGui::TextUnformatted(name.c_str());
            if (dot >= 0) {
                const ImVec2 end = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(end.x + 10, end.y - line * 0.5f), 3,
                                                            ImGui::GetColorU32(dot ? colors.green : colors.surface2));
            }
            if (chosen) {
                ImGui::SetCursorPos(ImVec2(at.x + width - 24, at.y + 6));
                ImGui::TextColored(colors.blue, ICON_FA_CHECK);
            }
            ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
            ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
            return clicked;
        };
        if (row("local", ICON_FA_LAPTOP, "This computer", !away, -1)) {
            selectMachine("");
            ImGui::CloseCurrentPopup();
        }
        for (const auto& host : machineHosts()) {
            if (row("h" + host, ICON_FA_SERVER, host, host == data.machine, Ssh::connected(host))) {
                selectMachine(host);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::Separator();
        if (row("add", ICON_FA_PLUS, "Add a machine...", false, -1)) {
            machineAdding = machineFocus = true;
            machineError.clear();
            machineAskSecret = false;
            machineSecret.clear();
            machineTrying.clear();
            machineInput[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (!pickError.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(colors.red, ICON_FA_TRIANGLE_EXCLAMATION);
        if (ImGui::IsItemHovered()) {
            tip("%s", pickError.c_str());
        }
    }

    if (remove >= 0) {
        const bool wasCurrent = remove == current;
        terminals.erase(data.threads[remove].get());
        data.threads.erase(data.threads.begin() + remove); // stops its agent
        current = wasCurrent ? -1 : current - (remove < current ? 1 : 0);
        save();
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

void App::selectMachine(const std::string& host) {
    pickError.clear();
    data.machine = host;
    const bool filtered = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size());
    if (filtered && data.projects[filterProject].host != host) {
        filterProject = -1; // that project is on another machine
        data.filter = {};
    }
    project = filterProject >= 0 ? filterProject : projectOn(host); // -1: new threads ask for a folder there
    save();
    if (!host.empty() && !Ssh::connected(host) && !pickOp.isRunning()) {
        pickOp.start([host] {
            MachineTry out{.host = host};
            out.ok = Ssh::session(host, "", out.error) != nullptr;
            return out;
        });
    }
}

// a flat button for the title bar: room around the icon, filled while what it opens is open
bool App::barButton(const char* icon, bool on, bool hideIcon) {
    const Colors colors = themeColors();
    ImGui::PushStyleColor(ImGuiCol_Button, on ? colors.surface1 : ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface0);
    ImGui::PushStyleColor(ImGuiCol_Text, hideIcon ? ImVec4(0, 0, 0, 0) : on ? colors.text : colors.subtext0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Round::Row);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    const bool pressed = ImGui::Button(icon, ImVec2(30, 22));
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    return pressed;
}

// the sidebar glyph (the icon font has none): a rounded window with a divider near the left, the left pane filled while shown
bool App::sidebarToggle(bool shown) {
    const Colors colors = themeColors();
    const bool pressed = barButton("##sidebar-toggle", false, true);
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    const ImVec2 size(16, 13);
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
void App::sidebarButtons(bool phoneList) {
    const Colors colors = themeColors();
    const bool picked = filterProject >= 0 && filterProject < static_cast<int>(data.projects.size());
    const bool openFilter = phoneList ? std::exchange(filterWant, false) : barButton(ICON_FA_BARS_STAGGERED, picked, picked);
    if (picked && !phoneList) {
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
    if (!phoneList && ImGui::IsItemHovered()) {
        tip("%s", filterProject >= 0 && filterProject < static_cast<int>(data.projects.size())
                                    ? std::filesystem::path(data.projects[filterProject].cwd).filename().string().c_str()
                                    : "All projects");
    }
    // under its button, left edges aligned
    const float popupWidth = std::min(300.0f, ImGui::GetIO().DisplaySize.x - 16); // a phone is narrower than the list
    ImGui::SetNextWindowPos(phoneList ? ImVec2(8, 56)
                                      : ImVec2(std::clamp(ImGui::GetItemRectMin().x, 8.0f, ImGui::GetIO().DisplaySize.x - popupWidth - 8), ImGui::GetItemRectMax().y + 6));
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
                ImGui::TextColored(colors.subtext0, ICON_FA_FOLDER_OPEN);
            } else {
                projectBadge(name);
            }
            ImGui::SameLine(at.x + 42);
            ImGui::TextUnformatted(name.c_str());
            if (index == filterProject) {
                ImGui::SetCursorPos(ImVec2(at.x + width - 24, at.y + 6));
                ImGui::TextColored(colors.blue, ICON_FA_CHECK);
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
            filterProject = -1;
            data.filter = {};
            save();
            ImGui::CloseCurrentPopup();
        }
        for (int i = 0; i < static_cast<int>(data.projects.size()); ++i) {
            if (data.projects[i].host != data.machine) {
                continue; // the machine picked at the bottom has its own projects
            }
            const std::string name = std::filesystem::path(data.projects[i].cwd).filename().string();
            if (matches(name) && row(i, name)) {
                filterProject = i;
                data.filter = data.projects[i];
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
    if (phoneList) {
        return;
    }
    ImGui::SameLine(0, 6);
    if (barButton(ICON_FA_FOLDER_PLUS, false)) {
        paletteOpen();
    }
    if (ImGui::IsItemHovered()) {
        tip("Add project");
    }
    ImGui::SameLine(0, 6);
    if (barButton(ICON_FA_PEN_TO_SQUARE, false)) {
        newThread(project);
    }
    if (ImGui::IsItemHovered()) {
        tip("New thread");
    }
}

#include "tip.hpp"
#include "app.hpp"
#include "trace.hpp"
#include "home.hpp"
#include "text.hpp"

#include "imshell/button.hpp"
#include "imshell/components.hpp"
#include "colors.hpp"
#include "imgui_internal.h" // the input's caret
#include <algorithm>
#include <climits>
#include <cstdlib>

using Theme = imshell::Theme;
namespace ui = imshell::ui;
namespace fs = std::filesystem;

namespace {
    struct Row {
        std::string icon, title, detail;
        bool live = false; // a host the app holds a connection to: a green dot
        std::vector<int> hits; // the typed characters found in the title, drawn in colour
    };

    bool matches(const std::string& text, const std::string& query) {
        const auto it = std::ranges::search(text, query, [](char a, char b) {
                            return std::tolower(static_cast<unsigned char>(a)) ==
                                   std::tolower(static_cast<unsigned char>(b));
                        }).begin();
        return query.empty() || it != text.end();
    }

    // a subsequence match, case blind: hits are the matched byte offsets; the score favours a prefix, a word start and runs. -1 = no match
    int fuzzy(const std::string& text, const std::string& query, std::vector<int>& hits) {
        hits.clear();
        int score = 0, run = 0;
        size_t at = 0;
        for (const char q : query) {
            const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(q)));
            while (at < text.size() && std::tolower(static_cast<unsigned char>(text[at])) != lower) {
                ++at;
                run = 0;
            }
            if (at == text.size()) {
                return -1;
            }
            const bool start = at == 0 || !std::isalnum(static_cast<unsigned char>(text[at - 1]));
            score += 1 + (at == hits.size() ? 8 : 0) + (start ? 4 : 0) + 2 * run;
            hits.push_back(static_cast<int>(at));
            ++run;
            ++at;
        }
        return score - static_cast<int>(text.size()) / 8;
    }

    std::vector<std::string> localDirs(const std::string& path, std::string& error) {
        std::vector<std::string> out;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(path, ec)) {
            if (std::error_code e; entry.is_directory(e)) {
                out.push_back(entry.path().filename().string());
            }
        }
        if (ec) {
            error = "Could not open " + path;
        }
        std::ranges::sort(out);
        return out;
    }
} // namespace

void App::paletteOpen(bool actions) {
    trace::act("palette", actions ? "actions" : "open quickly");
    Palette& p = palette;
    p.wantOpen = true;
    p.step = actions ? Palette::Step::Actions : Palette::Step::Sources;
    p.direct = false;
    // a folder is added on the working machine: browse it at once, no choice of source
    if (!actions && !data.machine.empty() && !p.op.isRunning()) {
        p.direct = true;
        p.step = Palette::Step::Browse;
        p.host = data.machine;
        p.dir.clear();
        p.dirs.clear();
        p.home.clear();
        paletteGo(data.machine, "");
    }
}

// list a folder of the host ("" = its home folder); a remote host is connected first
void App::paletteGo(const std::string& host, std::string path) {
    Palette& p = palette;
    if (p.op.isRunning()) {
        return;
    }
    p.error.clear();
    if (path.starts_with("~")) {
        path.replace(0, 1, p.home);
    }
    if (host.empty()) {
        const char* home = homeEnv();
        p.home = home ? home : "/";
        std::error_code ec;
        const fs::path abs = fs::weakly_canonical(path.empty() ? p.home : path, ec);
        std::string error;
        auto dirs = localDirs(abs.string(), error);
        if (!error.empty()) {
            p.error = error;
            p.typed = false;
            return;
        }
        p.host.clear();
        p.dir = abs.string();
        p.dirs = std::move(dirs);
        p.step = Palette::Step::Browse;
        if (!std::exchange(p.typed, false)) { // a typed path keeps the field as typed
            ++p.arrivals;
            p.requested = p.dir;
            p.query.clear();
            p.selected = 0;
            p.focus = true;
        }
        return;
    }
    p.op.start([host, path, secret = p.secret] {
        Palette::Listing out;
        const auto session = Ssh::session(host, secret, out.error);
        if (!session) {
            return out;
        }
        out.path = session->realpath(path.empty() ? "." : path, out.error.message);
        if (!out.path.empty()) {
            out.dirs = session->listDirs(out.path, out.error.message);
            out.ok = out.error.message.empty();
        }
        return out;
    });
}

void App::paletteDraw() {
    Palette& p = palette;
    const Colors colors = themeColors();
    if (std::exchange(p.wantOpen, false)) {
        p.query.clear();
        p.error.clear();
        p.askSecret = false;
        p.selected = 0;
        p.focus = true;
        ImGui::OpenPopup("##palette");
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->WorkPos.y + 90), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(std::min(580.0f, vp->WorkSize.x - 32), 0));
    // darker than a row's highlight, so the selected row shows
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 14));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool shown = ImGui::BeginPopupModal(
        "##palette", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (!shown) {
        return;
    }
    p.op.check([&](Palette::Listing got) {
        p.error = got.error.message;
        p.askSecret = got.error.needsSecret;
        if (!got.ok && p.direct) { // it could not be listed: the hosts step shows why, and asks for a password
            p.direct = false;
            p.step = Palette::Step::Host;
        }
        if (!got.ok) {
            p.typed = false; // the typed path stays in the field, with the error below
            return;
        }
        if (p.step == Palette::Step::Host || p.dir.empty()) {
            p.home = got.path; // the first listing of a host is its home folder
        }
        p.dir = got.path;
        const bool typed = std::exchange(p.typed, false); // a typed path: the field is the user's, left alone
        if (!typed) {
            ++p.arrivals;
            p.requested = got.path;
            p.query.clear();
        }
        p.dirs = std::move(got.dirs);
        p.step = Palette::Step::Browse;
        p.secret.clear();
        if (!typed) {
            p.selected = 0;
            p.focus = true;
        }
    });

    // the rows of this step, narrowed by what is typed
    std::vector<Row> rows;
    const char* hint = "Search...";
    const char* heading = "Sources";
    std::vector<int> targets; // Actions: a project (>= 0) or thread (-2 - index) per row
    constexpr int terminalRow = INT_MIN; // or the terminal toggle
    constexpr int settingsRow = INT_MIN + 1;
    constexpr int logRow = INT_MIN + 2;
    constexpr int linkRow = INT_MIN + 3;
    if (p.step == Palette::Step::Actions) {
        hint = "Search commands, projects, and threads...";
        heading = "Actions";
        auto offer = [&](Row row, int target) {
            if (matches(row.title, p.query)) {
                rows.push_back(std::move(row));
                targets.push_back(target);
            }
        };
        offer({icon::folder_plus(), "Add project", "A folder here or on another machine"}, -1);
        offer({icon::gear(), "Settings", "Look, agents, machines, alerts"}, settingsRow);
        if (current >= 0) {
            offer({icon::terminal(), "Toggle terminal", "A shell in this thread's folder"}, terminalRow);
            offer({icon::list(), "Agent log", "Every line sent to and from the agent"}, logRow);
            offer({icon::link(), "Open link or forward port", "A URL, or a port on this thread's machine"}, linkRow);
        }
        for (int i = 0; i < static_cast<int>(data.projects.size()); ++i) {
            const auto& project = data.projects[i];
            offer({icon::pen_to_square(),
                   "New thread in " + fs::path(project.cwd).filename().string(),
                   project.host.empty() ? project.cwd : project.host + ":" + project.cwd},
                  i);
        }
        for (int i = 0; i < static_cast<int>(data.threads.size()); ++i) {
            const Thread& t = *data.threads[i];
            if (!t.title.empty()) {
                offer({icon::arrow_up(), cut(t.title, 60),
                       fs::path(t.projectDir()).filename().string()},
                      -2 - i);
            }
        }
    } else if (p.step == Palette::Step::Sources) {
        for (const Row& row :
             {Row{icon::folder_plus(), "Local folder", "Browse a folder on this machine"},
              Row{icon::server(), "Remote project", "A folder on another machine, over ssh"}}) {
            if (matches(row.title, p.query)) {
                rows.push_back(row);
            }
        }
    } else if (p.step == Palette::Step::Host) {
        hint = "user@host, or a name from ~/.ssh/config";
        heading = "Hosts";
        std::vector<std::string> known = data.machines; // added in Settings first
        for (const auto& project : data.projects) {
            if (!project.host.empty() && std::ranges::find(known, project.host) == known.end()) {
                known.push_back(project.host);
            }
        }
        for (const auto& name : Ssh::configHosts()) {
            if (std::ranges::find(known, name) == known.end()) {
                known.push_back(name);
            }
        }
        for (const auto& name : known) {
            if (matches(name, p.query)) {
                const auto there = std::ranges::count(data.projects, name, &Store::Project::host);
                const bool live = Ssh::connected(name);
                std::string detail = live ? "Connected" : "";
                if (there > 0) {
                    detail += (detail.empty() ? "" : "  ·  ") + std::to_string(there) + (there == 1 ? " project" : " projects");
                }
                rows.push_back({icon::server(), name, detail, live});
            }
        }
    } else if (p.step == Palette::Step::Link) {
        hint = "A URL, or a port (3000)";
        heading = "Link";
    } else {
        hint = "Type a path";
        heading = "Directories";
        // the field holds the whole path: what follows its last slash filters the folder before it
        const std::string tail = p.query.substr(p.query.rfind('/') == std::string::npos ? 0 : p.query.rfind('/') + 1);
        std::vector<std::pair<int, Row>> scored;
        for (const auto& name : p.dirs) {
            Row row{icon::folder(), name, ""};
            // hidden folders only when asked for by a leading dot
            if (name.starts_with(".") && !tail.starts_with(".")) {
                continue;
            }
            if (const int score = fuzzy(name, tail, row.hits); score >= 0) {
                scored.emplace_back(score, std::move(row));
            }
        }
        std::ranges::stable_sort(scored, std::greater<>{}, &std::pair<int, Row>::first);
        if (!p.dir.empty() && p.dir != "/" && tail.empty()) {
            rows.push_back({icon::turn_up(), "..", ""});
        }
        for (auto& [score, row] : scored) {
            rows.push_back(std::move(row));
        }
    }
    p.selected = std::clamp(p.selected, 0, std::max(0, static_cast<int>(rows.size()) - 1));

    // header: back, where we are, the input, and Add while browsing
    const bool browsing = p.step == Palette::Step::Browse;
    bool back = false;
    if (!p.direct) {
        back = imshell::IconButton(icon::arrow_left());
    }
    ImGui::SameLine();
    if (browsing) {
        if (!p.host.empty()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(colors.subtext0, "%s:", p.host.c_str());
            ImGui::SameLine();
        }
    }
    // a folder as shown in the field: under home as ~/..., always ending in a slash
    const auto tilde = [&](const std::string& dir) {
        if (dir.empty()) {
            return std::string();
        }
        if (dir == "/") {
            return dir;
        }
        if (!p.home.empty() && (dir == p.home || dir.starts_with(p.home + "/"))) {
            return "~" + dir.substr(p.home.size()) + "/";
        }
        return dir + "/";
    };
    const float addWidth = browsing ? 90.0f : 0.0f;
    const std::string before = p.query;
    // a field being edited ignores changes to its text: when a step or a folder change
    // empties it, it becomes a new field
    static std::string shownFor;
    static int fieldId = 0;
    const std::string where = std::to_string(static_cast<int>(p.step)) + p.host + "\n" + std::to_string(p.arrivals);
    if (where != shownFor) {
        shownFor = where;
        ++fieldId;
        if (!p.carry.empty()) { // a typed path whose folder is now listed
            p.query = std::exchange(p.carry, "");
        } else if (browsing) { // the field holds the whole path, ready to edit
            p.query = tilde(p.dir);
        } else {
            p.query.clear();
        }
        p.focus = true;
    }
    const bool fresh = p.focus; // the field takes the keyboard this frame: ImGui selects all its text then
    ImGui::PushID(fieldId);
    if (std::exchange(p.focus, false)) {
        ImGui::SetKeyboardFocusHere();
    }
    bool enter = ui::TextField("##query", p.query,
                               {.placeholder = hint,
                                .width = ImGui::GetContentRegionAvail().x - addWidth -
                                         (browsing ? ImGui::GetStyle().ItemSpacing.x : 0),
                                .flags = ImGuiInputTextFlags_EnterReturnsTrue});
    // the caret goes after the path, so the next key adds to it instead of replacing it. the field is active a frame
    // after it is asked to be (and selects all then), so this waits for it, for a few frames at most
    static int caretWait = 0;
    if (fresh && browsing) {
        caretWait = 6;
    }
    if (caretWait > 0) {
        --caretWait;
        if (ImGui::IsItemActive()) {
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(ImGui::GetActiveID())) {
                st->SetSelection(st->TextLen, st->TextLen);
                caretWait = 0;
            }
        }
    }
    ImGui::PopID();
    if (p.query != before) {
        p.selected = 0;
    }
    // a typed path follows to its folder, once per change: the part up to the last slash is listed, what follows filters it
    if (browsing && !p.op.isRunning() && p.query != before && p.query.find('/') != std::string::npos) {
        std::string base = p.query.substr(0, p.query.rfind('/'));
        if (base.empty()) {
            base = "/"; // "/x" is under the root
        } else if (base == "~" || base.starts_with("~/")) {
            base = p.home + base.substr(1);
        } else if (!base.starts_with("/")) {
            base = p.home + "/" + base; // a relative path starts at home, like the field did before it was selected and typed over
        }
        if (base != p.requested) {
            p.requested = base;
            p.typed = true;
            paletteGo(p.host, base);
        }
    }
    const ImGuiIO& io = ImGui::GetIO();
    bool add = false;
    if (browsing) {
        ImGui::SameLine();
        add = imshell::Button("Add", imshell::ButtonVariant::Primary, ImVec2(addWidth, 0));
        if (ImGui::IsItemHovered()) {
            tip("Add this folder (Cmd/Ctrl+Enter)");
        }
        if (enter && (io.KeySuper || io.KeyCtrl)) {
            add = true;
            enter = false;
        }
    }
    if (p.step == Palette::Step::Host && p.askSecret) {
        enter |= ui::TextField("Password or key passphrase", p.secret,
                               {.password = true, .flags = ImGuiInputTextFlags_EnterReturnsTrue});
    }

    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        ++p.selected;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        --p.selected;
    }
    if (browsing && ImGui::IsKeyPressed(ImGuiKey_Tab)) {
        enter = true; // completes the selected folder
    }
    if (!p.direct && ImGui::IsKeyPressed(ImGuiKey_Backspace) && before.empty()) {
        back = true;
    }
    p.selected = std::clamp(p.selected, 0, std::max(0, static_cast<int>(rows.size()) - 1));

    ImGui::Spacing();
    ImGui::TextColored(colors.subtext0, "%s", heading);
    int picked = -1;
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6);
    ImGui::BeginChild("rows", ImVec2(0, 300));
    ImGui::PopStyleVar();
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        ImGui::PushID(i);
        const float height = rows[i].detail.empty()
                                 ? ImGui::GetTextLineHeight() + 12
                                 : ImGui::GetTextLineHeight() * 2 + ImGui::GetStyle().ItemSpacing.y + 12;
        const ImVec2 at = ImGui::GetCursorPos();
        if (rowButton("##row", i == p.selected, height, ImGuiSelectableFlags_DontClosePopups)) {
            picked = i;
        }
        if (i == p.selected && (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ||
                                ImGui::IsKeyPressed(ImGuiKey_UpArrow))) {
            ImGui::SetScrollHereY();
        }
        const ImVec2 next = ImGui::GetCursorPos();
        ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 6));
        // icons differ in width: the titles start in one column
        ImGui::TextUnformatted(rows[i].icon.c_str());
        ImGui::SameLine(at.x + 10 + 30);
        if (rows[i].hits.empty()) {
            ImGui::TextUnformatted(rows[i].title.c_str());
        } else { // runs of matched and plain characters, side by side
            const std::string& title = rows[i].title;
            size_t from = 0;
            while (from < title.size()) {
                const bool hit = std::ranges::find(rows[i].hits, static_cast<int>(from)) != rows[i].hits.end();
                size_t to = from + 1;
                while (to < title.size() && (std::ranges::find(rows[i].hits, static_cast<int>(to)) != rows[i].hits.end()) == hit) {
                    ++to;
                }
                if (from > 0) {
                    ImGui::SameLine(0, 0);
                }
                ImGui::TextColored(hit ? colors.blue : colors.text, "%.*s", static_cast<int>(to - from), title.c_str() + from);
                from = to;
            }
        }
        if (rows[i].live) {
            const ImVec2 end = ImGui::GetItemRectMax();
            const float r = 3.5f;
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(end.x + 10 + r, end.y - ImGui::GetTextLineHeight() * 0.5f), r,
                                                        ImGui::GetColorU32(colors.green));
        }
        if (!rows[i].detail.empty()) {
            ImGui::SetCursorPosX(at.x + 10 + 30);
            ImGui::TextColored(colors.overlay1, "%s", rows[i].detail.c_str());
        }
        ImGui::SetCursorPos(next);
        ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (enter && !rows.empty()) {
        picked = p.selected;
    }

    if (p.op.isRunning()) {
        ui::Progress(-1, p.step == Palette::Step::Host ? "Connecting" : "Loading");
    }
    if (!p.error.empty()) {
        ui::Callout(p.askSecret ? "Sign in" : "Could not open", p.error.c_str(),
                    p.askSecret ? ui::Tone::Warning : ui::Tone::Danger);
    }
    if (vp->WorkSize.x >= 560) { // a phone has no keys to hint at
        ImGui::Separator();
        ImGui::TextColored(colors.overlay1, p.direct ? "Up/Down navigate    Enter select    Esc close"
                                                     : "Up/Down navigate    Enter select    Backspace back    Esc close");
    }

    // act on what was chosen
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape);
    if (p.step == Palette::Step::Actions) {
        close |= back && before.empty() && !ImGui::IsKeyPressed(ImGuiKey_Backspace);
        if (picked >= 0 && targets[picked] == linkRow) {
            p.step = Palette::Step::Link;
            p.query.clear();
            p.focus = true;
        } else if (picked >= 0 && targets[picked] == -1) {
            p.step = Palette::Step::Sources;
            p.query.clear();
            p.focus = true;
        } else if (picked >= 0) {
            close = true;
            if (targets[picked] == terminalRow) {
                toggleTerminal();
            } else if (targets[picked] == logRow) {
                logOpen(*data.threads[current]);
            } else if (targets[picked] == settingsRow) {
                settingsWant = true;
            } else if (targets[picked] >= 0) {
                newThread(targets[picked], "", "palette");
            } else {
                select(-2 - targets[picked]);
            }
        }
    } else if (p.step == Palette::Step::Sources) {
        close |= back;
        if (picked >= 0 && rows[picked].title == "Local folder") {
            paletteGo("", "");
            p.focus = true;
        } else if (picked >= 0) {
            p.step = Palette::Step::Host;
            p.query.clear();
            p.focus = true;
        }
    } else if (p.step == Palette::Step::Host) {
        if (back) {
            p.step = Palette::Step::Sources;
            p.query.clear();
            p.error.clear();
            p.focus = true;
        } else if (picked >= 0 || (enter && !p.query.empty())) {
            // a listed host, or exactly what was typed
            p.host = picked >= 0 && !(enter && rows.empty()) ? rows[picked].title : Ssh::destination(p.query);
            paletteGo(p.host, "");
        }
    } else if (p.step == Palette::Step::Link) {
        if (back) {
            p.step = Palette::Step::Actions;
            p.query.clear();
            p.focus = true;
        } else if (enter && !p.query.empty() && current >= 0) {
            close = true;
            openLink(data.threads[current]->host, p.query);
        }
    } else {
        if (back) {
            p.step = p.host.empty() ? Palette::Step::Sources : Palette::Step::Host;
            p.query.clear();
            p.focus = true;
        } else if (add) {
            const int index = addProject(p.host, p.dir);
            close = true;
            newThread(index, "", "palette");
        } else if (picked >= 0) {
            const std::string& name = rows[picked].title;
            const std::string target = name == ".." ? fs::path(p.dir).parent_path().string() : (p.dir == "/" ? "" : p.dir) + "/" + name;
            p.requested = target;
            p.carry = tilde(target); // the field shows the folder just entered, ready for the next segment
            paletteGo(p.host, target);
            p.focus = true;
        }
    }
    if (close) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

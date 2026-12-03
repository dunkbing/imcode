#include "tip.hpp"
#include "app.hpp"
#include <cmath>
#include "imshell/spinner.hpp"
#include "home.hpp"
#include "remote.hpp"
#include "ssh.hpp"
#include "imgui_internal.h" // RenderArrow
#include "text.hpp"
#include "trace.hpp"

#include "imshell/clipboard.hpp"
#include "paste.hpp"
#include "imshell/image.hpp"
#include "imshell/native_menu.hpp"
#include "imshell/frames.hpp"
#include "imshell/shortcut_key.hpp"
#include <fstream>
#include <iterator>
#include <cstring>
#include <chrono>
#include "imshell/markdown.hpp"
#include "imshell/button.hpp"
#include "imshell/file_dialog.hpp"
#include "imshell/components.hpp"
#include "colors.hpp"
#include "rank.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <cstdlib>
#include <format>
#include <functional>
#include <optional>

using Theme = imshell::Theme;
namespace ui = imshell::ui;

namespace {
    const acp::ConfigOption* optionOf(const Thread& t, const char* category) {
        for (const auto& option : t.config) {
            if (option.category == category && option.type == "select" &&
                option.currentValue.is_string()) {
                return &option;
            }
        }
        return nullptr;
    }

    std::string currentName(const acp::ConfigOption* option) {
        if (!option) {
            return "";
        }
        const std::string value = option->currentValue.get<std::string>();
        for (const auto& choice : option->options) {
            if (choice.value == value) {
                return choice.name;
            }
        }
        return value;
    }

    // a row of a picker list: padded, the whole row lit when chosen, a check at its right.
    // lead draws what goes before the label (an icon)
    bool pickRow(const std::string& id, const std::string& label, bool chosen,
                 const std::function<void()>& lead = nullptr) {
        const Colors colors = themeColors();
        const float line = ImGui::GetTextLineHeight();
        const float height = line + 8;
        const ImVec2 at = ImGui::GetCursorPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const bool clicked =
            rowButton(("##" + id).c_str(), chosen, height, ImGuiSelectableFlags_DontClosePopups);
        const ImVec2 next = ImGui::GetCursorPos();
        ImGui::SetCursorPos(ImVec2(at.x + 8, at.y + 4));
        if (lead) {
            lead();
            ImGui::SameLine(0, 8);
        }
        // room left of the check column, whole characters only
        const float room = width - 8 - 28 - (ImGui::GetCursorPos().x - at.x - 8);
        std::string shown = label;
        if (ImGui::CalcTextSize(shown.c_str()).x > room) {
            while (!shown.empty() && ImGui::CalcTextSize((shown + "...").c_str()).x > room) {
                while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80) {
                    shown.pop_back();
                }
                if (!shown.empty()) {
                    shown.pop_back();
                }
            }
            shown += "...";
        }
        ImGui::TextUnformatted(shown.c_str());
        if (chosen) {
            ImGui::SetCursorPos(ImVec2(at.x + width - 24, at.y + 4));
            ImGui::TextColored(colors.blue, "%s", icon::check());
        }
        // imgui wants an item after a cursor move; placed so it adds no second row gap
        ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y));
        ImGui::Dummy(ImVec2(0, 0));
        return clicked;
    }

    // one setting as a list
    void choices(Thread& t, const acp::ConfigOption& option, const char* filter = "") {
        const std::string value = option.currentValue.get<std::string>();
        for (const auto& choice : option.options) {
            const auto found = std::ranges::search(choice.name, std::string(filter), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            });
            if (filter[0] && found.empty()) {
                continue;
            }
            if (pickRow(option.id + "/" + choice.value, choice.name, choice.value == value)) {
                t.setConfig(option.id, choice.value);
            }
        }
    }
} // namespace

namespace {
    // what the start-up indicator says: the step it is on and how long it has taken
    std::string startLabel(const Thread& t) {
        static std::map<const Thread*, std::chrono::steady_clock::time_point> since;
        if (!t.starting()) {
            since.erase(&t);
            return {};
        }
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now() - since.try_emplace(&t, std::chrono::steady_clock::now()).first->second)
                              .count();
        return std::format("{}  ·  {}s", t.startStep(), secs);
    }
    bool foldable(const Item& it) {
        return it.kind == Item::Kind::Tool && it.changes.empty() &&
               (it.toolStatus == "completed" || it.toolStatus == "failed");
    }
} // namespace

// the line standing for tool calls [from, to): how many, and what kinds. true when clicked
bool App::toolGroupRow(Thread& t, size_t from, size_t to, float width, bool shown) {
    const Colors colors = themeColors();
    std::vector<std::string> kinds; // the first word of each title, once each
    int failed = 0;
    for (size_t k = from; k < to; ++k) {
        const std::string& title = t.items[k].toolTitle;
        const std::string kind = title.substr(0, title.find(' '));
        if (!kind.empty() && std::ranges::find(kinds, kind) == kinds.end() && kinds.size() < 4) {
            kinds.push_back(kind);
        }
        failed += t.items[k].toolStatus == "failed";
    }
    std::string label = std::format("{} tool calls", to - from);
    for (size_t k = 0; k < kinds.size(); ++k) {
        label += (k == 0 ? "  ·  " : ", ") + kinds[k];
    }
    if (failed > 0) {
        label += std::format("  ·  {} failed", failed);
    }
    ImGui::PushID(static_cast<int>(from));
    const bool clicked = ImGui::Selectable("##group", false, 0, ImVec2(width, ImGui::GetTextLineHeight() + 10));
    // the chevron in a slot of its own width: the open and shut ones differ, the text stays put
    const ImVec2 at = ImGui::GetItemRectMin();
    const float slot = ImGui::CalcTextSize(icon::chevron_right()).x;
    const float down = ImGui::CalcTextSize(icon::chevron_down()).x;
    const float y = at.y + (ImGui::GetItemRectSize().y - ImGui::GetTextLineHeight()) * 0.5f;
    const ImU32 tone = ImGui::GetColorU32(failed > 0 ? colors.peach : colors.overlay1);
    const float slotWidth = std::max(slot, down);
    const char* chevron = shown ? icon::chevron_down() : icon::chevron_right();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddText(ImVec2(at.x + 4 + (slotWidth - ImGui::CalcTextSize(chevron).x) * 0.5f, y), tone, chevron);
    draw->AddText(ImVec2(at.x + 4 + slotWidth + 10, y), tone, label.c_str());
    ImGui::PopID();
    ImGui::Spacing();
    return clicked;
}

// a file's diff in a dark box: its name (true when clicked), +added -removed, then the lines
// tinted. at most maxHeight tall (0: fills the room), scrolling inside
bool App::diffBlock(const std::string& path, int added, int removed, const std::vector<Diff::Line>& lines, float maxHeight,
                   const std::function<void(int, char)>& onHunk, bool staged) {
    const Colors colors = themeColors();
    bool clicked = false;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.crust);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.surface1);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, Round::Row);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 0));
    const float lineHeight = ImGui::GetTextLineHeight() + 4;
    const float height = maxHeight > 0 ? std::min(maxHeight, lineHeight * static_cast<float>(lines.size() + 1) + 20) + 16 : 0;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 8));
    ImGui::BeginChild("change", ImVec2(0, height), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PopStyleVar();
    // the file: click to read it in the viewer
    const std::string label = std::string(icon::label(icon::file(), "  ").c_str()) + path;
    ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
    clicked = ImGui::Selectable(label.c_str(), false, 0, ImGui::CalcTextSize(label.c_str()));
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    if (added >= 0) {
        ImGui::SameLine();
        ImGui::TextColored(colors.green, "+%d", added);
        ImGui::SameLine();
        ImGui::TextColored(colors.red, "-%d", removed);
    }
    ImGui::Dummy(ImVec2(0, 4));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float width = std::max(ImGui::GetContentRegionAvail().x, 2000.0f);
    // which hunk each line is in: the '~' lines divide them
    std::vector<int> hunkNo;
    if (onHunk) {
        int n = 0;
        for (const Diff::Line& l : lines) {
            n += l.kind == '~';
            hunkNo.push_back(n);
        }
    }
    // only the lines in view are drawn: a long diff stays cheap
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(lines.size()), lineHeight);
    while (clipper.Step()) {
        for (int k = clipper.DisplayStart; k < clipper.DisplayEnd; ++k) {
            const Diff::Line& line = lines[static_cast<size_t>(k)];
            const ImVec2 at = ImGui::GetCursorScreenPos();
            if (line.kind == '+' || line.kind == '-') {
                ImVec4 tint = line.kind == '+' ? colors.green : colors.red;
                tint.w = 0.14f;
                draw->AddRectFilled(at, ImVec2(at.x + width, at.y + lineHeight), ImGui::GetColorU32(tint));
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x + 4, at.y + 2));
            if (line.kind == '~') {
                ImGui::TextColored(colors.overlay0, "...");
            } else {
                ImGui::TextColored(line.kind == '+' ? colors.green : line.kind == '-' ? colors.red : colors.subtext0,
                                   "%c %s", line.kind, line.text.c_str());
            }
            // the first line of a hunk: stage or unstage it, or throw it away
            if (onHunk && line.kind != '~' && (k == 0 || lines[static_cast<size_t>(k) - 1].kind == '~')) {
                using Action = std::pair<const char*, char>;
                const std::vector<Action> actions = staged ? std::vector<Action>{{"Unstage", 'u'}} : std::vector<Action>{{"Stage", 's'}, {"Discard", 'd'}};
                float x = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 14;
                ImGui::PushID(k);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface1);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, colors.surface2);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
                for (auto action = actions.rbegin(); action != actions.rend(); ++action) { // right to left
                    x -= ImGui::CalcTextSize(action->first).x + 2 * ImGui::GetStyle().FramePadding.x;
                    ImGui::SetCursorScreenPos(ImVec2(x, at.y - 1));
                    if (ImGui::SmallButton(action->first)) {
                        onHunk(hunkNo[static_cast<size_t>(k)], action->second);
                    }
                    x -= 4;
                }
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(3);
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + lineHeight));
            ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    return clicked;
}

// how a file is named in the text: spaces break the mention, so the name is quoted (an agent that reads escapes gets those)
static std::string mentionOf(const std::string& agentId, const std::string& file) {
    if (file.find(' ') == std::string::npos) {
        return "@" + file;
    }
    if (agentId.starts_with("gemini")) {
        std::string out = "@";
        for (const char c : file) {
            out += c == ' ' ? std::string("\\ ") : std::string(1, c);
        }
        return out;
    }
    return "@\"" + file + "\"";
}

void App::transcriptItem(Thread& t, Item& it, int index, float width) {
    const Colors colors = themeColors();
    ImGui::PushID(index);
    // everything but the user's bubble sits in the reading column: cards and the markdown
    // renderer fill the window they are in
    const bool boxed = it.kind != Item::Kind::User;
    ImVec2 bubbleMin, bubbleMax; // the user's bubble, for its right-click
    if (boxed) {
        ImGui::BeginChild("item", ImVec2(width, 0), ImGuiChildFlags_AutoResizeY);
    }
    switch (it.kind) {
    case Item::Kind::User: {
        // a bubble at the right, as wide as its text up to most of the column
        const float pad = 12;
        const ImVec2 size = ImGui::CalcTextSize(it.text.c_str(), nullptr, false, width * 0.75f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 min(at.x + width - size.x - 2 * pad, at.y);
        const ImVec2 max(at.x + width, at.y + size.y + 2 * pad);
        ImGui::GetWindowDrawList()->AddRectFilled(min, max, ImGui::GetColorU32(colors.surface0), Round::Panel);
        bubbleMin = min;
        bubbleMax = max;
        ImGui::SetCursorScreenPos(ImVec2(min.x + pad, min.y + pad));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + size.x + 1);
        ImGui::TextUnformatted(it.text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::SetCursorScreenPos(ImVec2(at.x, max.y));
        ImGui::Dummy(ImVec2(width, it.files.empty() ? Theme::Spacing::M : 2));
        // what went with it, under the bubble at the right
        for (const auto& file : it.files) {
            const std::string label = std::string(icon::label(icon::paperclip(), "  ").c_str()) + file;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + width - ImGui::CalcTextSize(label.c_str()).x);
            ImGui::TextColored(colors.overlay1, "%s", label.c_str());
        }
        break;
    }
    case Item::Kind::Assistant:
        markdownHost = t.host;
        {
            // a link shows the hand only while it would open (the shortcut key held, or a touch): a plain click selects text
            const ImGuiMouseCursor before = ImGui::GetMouseCursor();
            imshell::Markdown::Render(it.text, std::format("m{}", index));
            if (before != ImGuiMouseCursor_Hand && ImGui::GetMouseCursor() == ImGuiMouseCursor_Hand && !imshell::ShortcutKeyDown() &&
                ImGui::GetIO().MouseSource != ImGuiMouseSource_TouchScreen) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
            }
        }
        break;
    case Item::Kind::Thought:
        ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
        ImGui::TextWrapped("%s", it.text.c_str());
        ImGui::PopStyleColor();
        break;
    case Item::Kind::Tool: {
        // one line per call: its kind's icon, the kind, what it ran (cut to fit), the status at the right; it opens to the command and its output
        const std::string title = it.toolTitle.empty() ? "Tool" : it.toolTitle;
        const size_t space = title.find(' ');
        const std::string kind = title.substr(0, space);
        const std::string subject = space == std::string::npos ? std::string() : title.substr(space + 1);
        const bool bash = kind == "Bash";
        const char* glyph = bash                                                        ? icon::terminal()
                            : kind == "Read"                                            ? icon::doc_text()
                            : kind == "Edit" || kind == "Write" || kind == "MultiEdit"  ? icon::pencil()
                            : kind == "Skill"                                           ? icon::sparkles()
                            : kind == "Grep" || kind == "Glob" || kind == "Search"      ? icon::magnifying_glass()
                            : kind == "WebFetch" || kind == "WebSearch"                 ? icon::globe()
                                                                                        : icon::gear();
        const bool running = it.toolStatus.empty() || it.toolStatus == "in_progress" || it.toolStatus == "pending";
        const bool failed = it.toolStatus == "failed";
        const bool canOpen = !it.toolOutput.empty() || (bash && !subject.empty());
        const ImGuiID openId = ImGui::GetID("tool-open");
        bool open = ImGui::GetStateStorage()->GetBool(openId, false);
        const float line = ImGui::GetTextLineHeight();
        const float rowHeight = line + 12, indent = 30;
        const float avail = ImGui::GetContentRegionAvail().x;
        const ImVec2 top = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("tool", ImVec2(avail, rowHeight)) && canOpen) {
            open = !open;
            ImGui::GetStateStorage()->SetBool(openId, open);
            imshell::requestFrames(); // an auto-sized card settles a frame late: draw that one too
        }
        ImDrawList* draw = ImGui::GetWindowDrawList();
        if (ImGui::IsItemHovered() && canOpen) {
            draw->AddRectFilled(top, ImGui::GetItemRectMax(), ImGui::GetColorU32(colors.surface0), Round::Row);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        const float textY = top.y + (rowHeight - line) * 0.5f;
        const float slot = 26 + (it.toolPath.empty() ? 0 : ImGui::GetFrameHeight()); // the right side: the file button, the status
        draw->AddText(ImVec2(top.x + 6, textY), ImGui::GetColorU32(failed ? colors.red : colors.overlay1), glyph);
        draw->AddText(ImVec2(top.x + indent, textY), ImGui::GetColorU32(colors.text), kind.c_str());
        if (!subject.empty() && !(open && bash)) { // an open command is in the box below, not twice
            const float x = top.x + indent + ImGui::CalcTextSize(kind.c_str()).x + 8, room = avail - (x - top.x) - slot;
            std::string shown = subject;
            if (ImGui::CalcTextSize(shown.c_str()).x > room) { // cut to whole characters, with dots
                while (shown.size() > 1 && ImGui::CalcTextSize((shown + "...").c_str()).x > room) {
                    size_t start = shown.size() - 1; // where the last character begins
                    while (start > 0 && (static_cast<unsigned char>(shown[start]) & 0xC0) == 0x80) {
                        --start;
                    }
                    shown.resize(start);
                }
                shown += "...";
            }
            draw->AddText(ImVec2(x, textY), ImGui::GetColorU32(colors.subtext0), shown.c_str());
        }
        const ImVec2 mark(top.x + avail - 14, top.y + rowHeight * 0.5f);
        if (running) {
            imshell::SpinnerOverlay(draw, mark, 5, 1.5f, ImGui::GetColorU32(colors.overlay1));
            imshell::requestFrames(std::chrono::milliseconds(100));
        } else if (failed) {
            draw->AddText(ImVec2(mark.x - ImGui::CalcTextSize(icon::xmark()).x * 0.5f, textY), ImGui::GetColorU32(colors.red), icon::xmark());
        }
        if (!it.toolPath.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(top.x + avail - slot + 2, top.y + (rowHeight - ImGui::GetFrameHeight()) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
            if (ImGui::SmallButton(icon::arrow_up_right_from_square())) {
                showFile(it.toolPath);
            }
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
            if (ImGui::IsItemHovered()) {
                tip("Open %s", it.toolPath.c_str());
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + rowHeight));
        ImGui::Dummy(ImVec2(0, 0));
        if (open && it.changes.empty()) { // an edit shows as its diff instead
            // the command, then what it printed, each in a rounded box under the text
            // one box: the command at the top, what it printed under it
            const std::string command = bash && !subject.empty() ? "$ " + subject : std::string();
            const float width = ImGui::GetContentRegionAvail().x - indent, inner = width - 24;
            float wanted = 20 + 2 * ImGui::GetStyle().ItemSpacing.y + 6; // padding, the gaps between the texts, a little slack
            wanted += command.empty() ? 0 : ImGui::CalcTextSize(command.c_str(), nullptr, false, inner).y + (it.toolOutput.empty() ? 0 : 8);
            wanted += it.toolOutput.empty() ? 0 : ImGui::CalcTextSize(it.toolOutput.c_str(), nullptr, false, inner).y;
            if (!command.empty() || !it.toolOutput.empty()) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.mantle);
                ImGui::PushStyleColor(ImGuiCol_Border, colors.surface0);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, Round::Panel);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
                if (ImGui::BeginChild("##out", ImVec2(width, std::min(wanted, 300.0f)), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding)) {
                    if (!command.empty()) {
                        ImGui::TextWrapped("%s", command.c_str());
                        ImGui::Dummy(ImVec2(0, it.toolOutput.empty() ? 0 : 4));
                    }
                    ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
                    ImGui::TextWrapped("%s", it.toolOutput.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
            }
            ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        }
        for (size_t c = 0; c < it.changes.size(); ++c) {
            const Item::Change& change = it.changes[c];
            ImGui::PushID(static_cast<int>(c));
            if (diffBlock(change.path, change.added, change.removed, change.lines, 320) && !change.path.starts_with("/")) {
                showFile(change.path);
            }
            ImGui::PopID();
        }
        break;
    }
    case Item::Kind::Plan:
        ui::BeginCard("plan", "Plan");
        for (const auto& entry : it.plan) {
            const bool done = entry.status == "completed";
            const bool doing = entry.status == "in_progress";
            ImGui::TextColored(done ? colors.green : doing ? colors.yellow : colors.overlay0, "%s",
                               done ? icon::circle_check() : doing ? icon::circle_half_stroke() : icon::circle());
            ImGui::SameLine(0, 10);
            ImGui::PushStyleColor(ImGuiCol_Text, done ? colors.subtext0 : colors.text);
            ImGui::TextWrapped("%s", entry.content.c_str());
            ImGui::PopStyleColor();
        }
        ui::EndCard();
        break;
    case Item::Kind::Permission:
        ui::BeginCard("permission", "Permission");
        ImGui::TextWrapped("%s", it.permission.title.c_str());
        if (it.answered) {
            ImGui::TextColored(colors.subtext0, "-> %s", it.choice.c_str());
        }
        for (size_t i = 0; !it.answered && i < it.permission.options.size(); ++i) {
            const auto& option = it.permission.options[i];
            if (i > 0) {
                ImGui::SameLine(0, Theme::Spacing::S);
            }
            if (imshell::SmallButton(std::format("{}##p{}", option.name, i).c_str(),
                                    option.kind == "allow_once" ? imshell::ButtonVariant::Primary
                                                                : imshell::ButtonVariant::Secondary)) {
                t.answerPermission(it, option);
            }
        }
        ui::EndCard();
        break;
    case Item::Kind::Auth: {
        ui::BeginCard("auth", "Sign in required");
        // a copy: signing in may add an item, which moves the one `it` refers to
        std::optional<acp::AuthMethod> picked;
        if (it.answered) {
            ImGui::TextColored(colors.subtext0, "-> %s", it.choice.c_str());
            if (it.terminalSignIn) {
                if (t.signInExit != 0) { // the command ended with an error: what it printed is in the terminal
                    ImGui::TextColored(colors.red, "Sign-in did not complete (exit %d). See the terminal below.", t.signInExit);
                    if (imshell::SmallButton("Retry", imshell::ButtonVariant::Primary)) {
                        t.terminalCommand = t.signInCommand;
                    }
                    ImGui::SameLine(0, Theme::Spacing::S);
                } else {
                    ImGui::TextWrapped("Finish signing in in the terminal below; it continues by itself.");
                }
                if (imshell::SmallButton("Continue", imshell::ButtonVariant::Primary)) {
                    t.continueAfterTerminalSignIn(it);
                }
            }
        }
        for (size_t i = 0; !it.answered && i < it.authMethods.size(); ++i) {
            if (i > 0) {
                ImGui::SameLine(0, Theme::Spacing::S);
            }
            if (imshell::SmallButton(std::format("{}##a{}", it.authMethods[i].name, i).c_str(),
                                    i == 0 ? imshell::ButtonVariant::Primary
                                           : imshell::ButtonVariant::Secondary)) {
                picked = it.authMethods[i];
            }
        }
        ui::EndCard();
        if (picked) {
            t.signIn(it, *picked);
        }
        break;
    }
    case Item::Kind::Info:
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        ImGui::TextWrapped("%s", it.text.c_str());
        ImGui::PopStyleColor();
        if (it.loadEarlier && t.following()) {
            ImGui::SameLine();
            if (imshell::Button("Load earlier")) {
                t.loadEarlier();
            }
        }
        break;
    case Item::Kind::Error:
        ui::Callout("Error", it.text.c_str(), ui::Tone::Danger);
        if (!it.details.empty()) { // the agent's own lines: a fixed box, so opening it moves nothing else
            bool& shown = *ImGui::GetStateStorage()->GetBoolRef(ImGui::GetID("##details"));
            if (imshell::SmallButton(shown ? "Hide details##d" : "Show details##d", imshell::ButtonVariant::Secondary)) {
                shown = !shown;
            }
            if (shown) {
                ImGui::BeginChild("##detailsbox", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 6), ImGuiChildFlags_Borders);
                ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
                ImGui::TextWrapped("%s", it.details.c_str());
                ImGui::PopStyleColor();
                ImGui::EndChild();
            }
        }
        if (it.resumeChoice && !it.answered) {
            if (imshell::Button("Try again", imshell::ButtonVariant::Primary)) {
                it.answered = true;
                t.retryResume();
            }
            ImGui::SameLine();
            if (imshell::Button("Start a new session")) {
                it.answered = true;
                t.startOver();
            }
        }
        break;
    case Item::Kind::TurnChanges: {
        // what the turn did to the folder: click for the files and their diffs
        const std::string label = std::format("{}  {} {} changed", icon::code_compare(), it.filesChanged,
                                              it.filesChanged == 1 ? "file" : "files");
        const std::string counts = std::format("+{}  -{}", it.linesAdded, it.linesRemoved);
        const ImVec2 size(ImGui::CalcTextSize(label.c_str()).x + ImGui::CalcTextSize(counts.c_str()).x + 32,
                          ImGui::GetFrameHeight());
        const bool clicked = ImGui::InvisibleButton("##turn", size);
        const ImVec2 at = ImGui::GetItemRectMin();
        const bool hot = ImGui::IsItemHovered();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(hot ? colors.surface2 : colors.surface1),
                      Round::Row);
        const float y = at.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f;
        draw->AddText(ImVec2(at.x + 10, y), ImGui::GetColorU32(hot ? colors.text : colors.subtext0), label.c_str());
        const float x = at.x + 10 + ImGui::CalcTextSize(label.c_str()).x + 12;
        const std::string plus = std::format("+{}", it.linesAdded);
        draw->AddText(ImVec2(x, y), ImGui::GetColorU32(colors.green), plus.c_str());
        draw->AddText(ImVec2(x + ImGui::CalcTextSize((plus + "  ").c_str()).x, y), ImGui::GetColorU32(colors.red),
                      std::format("-{}", it.linesRemoved).c_str());
        if (hot) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        if (clicked) {
            changesOpen(t, it.treeFrom, it.treeTo);
        }
        break;
    }
    }
    if (boxed) {
        ImGui::EndChild();
        bubbleMin = ImGui::GetItemRectMin();
        bubbleMax = ImGui::GetItemRectMax();
    }
    // right-click a message: copy it as written (a reply as its markdown); a tool call: its
    // title, and its output under it
    if (it.kind == Item::Kind::User || it.kind == Item::Kind::Assistant || it.kind == Item::Kind::Tool) {
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
            ImGui::IsMouseHoveringRect(bubbleMin, bubbleMax)) {
            ImGui::OpenPopup("message");
        }
        if (ImGui::BeginPopup("message")) {
            if (ImGui::MenuItem(icon::label(icon::copy(), "  Copy").c_str())) {
                const std::string copied = it.kind != Item::Kind::Tool ? it.text
                                           : it.toolOutput.empty()     ? it.toolTitle
                                                                       : it.toolTitle + "\n\n" + it.toolOutput;
                ImGui::SetClipboardText(copied.c_str());
                ui::Toast("Copied", ui::Tone::Success, 2);
            }
            ImGui::EndPopup();
        }
    }
    ImGui::PopID();
    ImGui::Spacing();
}

// the input in a rounded box, with the agent/model picker and send inside it
// the input's height: three lines, growing with the wrapped text up to eight
// the box's inner padding and the gap between the text and the toolbar: fixed pixels, so nothing shifts on resize
constexpr float kComposerPadX = 12, kComposerPadY = 9, kComposerGap = 6;
constexpr float kComposerChrome = 2 * kComposerPadY + kComposerGap; // what the box adds to the input and the toolbar row
static float composerInputHeight(const char* text, float width) {
    const float line = ImGui::GetTextLineHeight();
    const float wrap = width - 2 * kComposerPadX - 2; // the text starts at the box's padding, no frame padding
    const float need = ImGui::CalcTextSize(text, nullptr, false, wrap).y + line; // a spare line: no jump on wrap
    return std::clamp(need, line * 3, line * 8);
}

void App::composer(Thread& t, float width) {
    const Colors colors = themeColors();
    const AcpAgentDef* def = AcpAgents::find(t.agentId);
    const float inputHeight = composerInputHeight(input, width);
    const float button = ImGui::GetFrameHeight();
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, Round::Panel);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.surface1);
    // a thin outline: the theme gives child windows none. read when the window begins
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kComposerPadX, kComposerPadY)); // read when the window begins
    ImGui::BeginChild("composer", ImVec2(width, inputHeight + button + kComposerChrome),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2); // the padding and the border size
    composerMin = ImGui::GetWindowPos();
    composerMax = ImVec2(composerMin.x + ImGui::GetWindowWidth(), composerMin.y + ImGui::GetWindowHeight());
    composerFrame = ImGui::GetFrameCount();
    if (std::exchange(focusInput, false)) {
        ImGui::SetKeyboardFocusHere();
    }
    // enter sends, ctrl+enter is a new line
    // the box around it is the frame: none of its own
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    const ImVec2 inputAt = ImGui::GetCursorPos();
    const ImVec2 boxAt = ImGui::GetWindowPos();
    // paste: a picture or copied files on the clipboard become attachments. the field would
    // also paste a copied file's name as text: its text is put back
    // from anywhere in the window (the transcript was clicked, say), unless another field is being typed in
    const bool pasteHere = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) ||
                           (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootWindow) && !ImGui::GetIO().WantTextInput &&
                            !ImGui::IsPopupOpen(0u, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    if (std::getenv("IMCODE_PASTE_LOG") && ImGui::IsKeyPressed(ImGuiKey_V, false)) { // to find why a paste is missed
        const ImGuiIO& io = ImGui::GetIO();
        std::fprintf(stderr, "paste: ctrl %d super %d shift %d alt %d focusedChild %d focusedRoot %d wantText %d here %d sys %d\n", io.KeyCtrl, io.KeySuper,
                     io.KeyShift, io.KeyAlt, ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows), ImGui::IsWindowFocused(ImGuiFocusedFlags_RootWindow),
                     io.WantTextInput, pasteHere, imshell::ShortcutKeyDown());
    }
    if (pasteHere &&
        (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V) ||
         // a modifier left down by a screenshot shortcut (its key-up never reaches the window) must not block the chord
         (imshell::ShortcutKeyDown() && ImGui::IsKeyPressed(ImGuiKey_V, false)))) {
        const auto tempDir = std::filesystem::temp_directory_path() / "imcode-pasted";
        // copied files as they are; a picture (a screenshot, a copied image) saved as a png
        const auto items = imshell::Clipboard::Read();
        PasteResult got = attachmentsFromClipboard(items, tempDir);
        std::vector<std::string>& pasted = got.files;
        // a wall of text (a log, a file) goes along as a file, not into the message
        const char* text = ImGui::GetClipboardText();
        if (pasted.empty() && text && std::strlen(text) > 4000) {
            std::error_code ec;
            std::filesystem::create_directories(tempDir, ec);
            const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
            const auto file = tempDir / ("pasted-" + std::to_string(stamp) + ".txt");
            if (std::ofstream(file, std::ios::binary) << text) {
                pasted.push_back(file.string());
            }
        }
        for (const auto& note : got.notes) {
            ui::Toast(note.c_str(), ui::Tone::Warning, 4); // what could not be attached, in the toast corner
        }
        trace::event("paste", std::format("kinds={} text_len={} files={} image={} result={}", got.kinds.empty() ? "none" : got.kinds,
                                          text ? std::strlen(text) : 0, pasted.size(), got.image,
                                          got.notes.empty() ? "ok" : "err " + got.notes.front()));
        if (!pasted.empty() || !got.notes.empty()) { // copied files (or a folder): the name the field also pastes as text is put back
            attachments.insert(attachments.end(), pasted.begin(), pasted.end());
            imshell::requestFrames(); // the strip is drawn before this point: an idle loop would show it late
            picker.replace = std::string(input);
            focusInput = true;
        }
    }
    // another client is writing this conversation: read only here, shown live
    ImGui::BeginDisabled(t.watching());
    const bool enterNow = ImGui::IsKeyPressed(ImGuiKey_Enter, false);
    const std::string before = enterNow ? input : "";
    // the text sits at the box's own padding: the field is drawn 2 px up and left with 2 px of its own padding, so the caret
    // (a 1 px line at the text start) is inside the field's clip rect rather than on its edge
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2, 2));
    ImGui::SetCursorPos(ImVec2(inputAt.x - 2, inputAt.y - 2));
    bool send = ImGui::InputTextMultiline(
        "##input", input, sizeof(input), ImVec2(-FLT_MIN, inputHeight),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CtrlEnterForNewLine |
            ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_WordWrap,
        [](ImGuiInputTextCallbackData* data) {
            // the only way to change a field's text while it is being edited
            auto* picker = static_cast<Picker*>(data->UserData);
            if (picker->replace) {
                data->DeleteChars(0, data->BufTextLen);
                data->InsertChars(0, picker->replace->c_str());
                picker->replace.reset();
            }
            if (picker->setCaret) { // a thread's draft comes back with its caret and selection
                const auto place = *std::exchange(picker->setCaret, std::nullopt);
                data->CursorPos = std::min(place[0], data->BufTextLen);
                data->SelectionStart = std::min(place[1], data->BufTextLen);
                data->SelectionEnd = std::min(place[2], data->BufTextLen);
            } else {
                picker->caret = data->CursorPos;
                picker->selA = data->SelectionStart;
                picker->selB = data->SelectionEnd;
            }
            return 0;
        },
        &picker);
    ImGui::PopStyleVar();
    // right-click: stock imgui has no menu on a text field, so the os draws one. the selection is the one the callback saw last frame
    const int chosen = imshell::NativeContextMenu("##inputMenu", [&] {
        const int len = static_cast<int>(std::strlen(input));
        const int from = std::clamp(std::min(picker.selA, picker.selB), 0, len), to = std::clamp(std::max(picker.selA, picker.selB), 0, len);
        const char* clip = ImGui::GetClipboardText();
        return std::vector<imshell::NativeMenuItem>{
            {.label = "Cut", .id = 1, .enabled = to > from},
            {.label = "Copy", .id = 2, .enabled = to > from},
            {.label = "Paste", .id = 3, .enabled = clip && *clip},
            imshell::NativeMenuItem::Separator(),
            {.label = "Select all", .id = 4, .enabled = len > 0},
        };
    });
    if (chosen >= 0) {
        const std::string whole = input;
        const int len = static_cast<int>(whole.size());
        const int from = std::clamp(std::min(picker.selA, picker.selB), 0, len), to = std::clamp(std::max(picker.selA, picker.selB), 0, len);
        auto put = [&](const std::string& text, int caret) {
            picker.replace = text.substr(0, sizeof(input) - 1);
            picker.setCaret = std::array<int, 3>{caret, caret, caret};
            focusInput = true;
        };
        if (chosen == 1) {
            ImGui::SetClipboardText(whole.substr(from, to - from).c_str());
            put(whole.substr(0, from) + whole.substr(to), from);
        } else if (chosen == 2) {
            ImGui::SetClipboardText(whole.substr(from, to - from).c_str());
        } else if (chosen == 3) {
            const char* clip = ImGui::GetClipboardText();
            const std::string pasted = clip ? clip : "";
            put(whole.substr(0, from) + pasted + whole.substr(to), from + static_cast<int>(pasted.size()));
        } else if (chosen == 4) {
            picker.setCaret = std::array<int, 3>{len, 0, len};
            focusInput = true;
        }
    }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2); // what the field took above itself
    // to find why enter does nothing: every press while the field is active, and what it did
    // (a press that sends deactivates the field in the same frame: active is false then)
    if (enterNow) {
        const ImGuiIO& io = ImGui::GetIO();
        // the field only takes a bare Enter: a modifier left down (a screenshot shortcut's key-up never reaches the window)
        // makes it ignore the key, no send and no new line. text unchanged on a press = that: send it
        const bool swallowed = !send && ImGui::IsItemActive() && before == input && !t.watching();
        trace::event("composer.enter", std::format("returned={} swallowed={} active={} wantText={} len={} files={} watching={} busy={} agent={} ctrl={} shift={} alt={} super={} was={}",
                                                    send, swallowed, ImGui::IsItemActive(), io.WantTextInput, std::strlen(input), attachments.size(),
                                                    t.watching(), t.busy(), t.hasAgent(), io.KeyCtrl, io.KeyShift, io.KeyAlt, io.KeySuper, before.size()));
        send |= swallowed;
    }
    ImGui::EndDisabled();
    if (t.watching()) {
        send = false;
        // in the empty field: why it is read only
        const ImVec2 at = ImGui::GetItemRectMin();
        ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + ImGui::GetStyle().FramePadding.x, at.y + ImGui::GetStyle().FramePadding.y),
                                            ImGui::GetColorU32(colors.yellow),
                                            icon::label(icon::tower_broadcast(), "  Live from another client (a terminal): read only until it goes quiet").c_str());
    }
    ImGui::PopStyleColor(3);
    // up/down in an empty input (or one still showing a recalled prompt): the prompts sent
    // in this thread, newest first
    {
        std::vector<const std::string*> sent;
        for (auto item = t.items.rbegin(); item != t.items.rend(); ++item) {
            if (item->kind == Item::Kind::User && !item->text.empty()) {
                sent.push_back(&item->text);
            }
        }
        const bool showing = recall >= 0 && recall < static_cast<int>(sent.size()) && *sent[recall] == input;
        if (!showing) {
            recall = -1;
        }
        if (ImGui::IsItemActive() && (showing || input[0] == 0)) {
            const int to = recall + (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? 1 : 0) -
                           (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : 0);
            if (to != recall && to >= -1 && to < static_cast<int>(sent.size())) {
                recall = to;
                picker.replace = to < 0 ? std::string() : sent[to]->substr(0, sizeof(input) - 1);
            }
        }
    }

    // "/" at the start: the agent's commands. "@" starting the last word: the project's files
    {
        const std::string text = input;
        const size_t word = text.find_last_of(" \t\n") + 1; // 0 when there is no space
        const bool commandMode = text.starts_with("/") && word == 0;
        if (commandMode) {
            t.wake(); // the commands come from the agent
        }
        // "@" starts a mention at the start of a word or after punctuation ("(@x"), not inside one ("a@b")
        size_t at = std::string::npos;
        for (size_t i = text.size(); i > word; --i) {
            const char before = i - 1 > word ? text[i - 2] : ' ';
            if (text[i - 1] == '@' && !(std::isalnum(static_cast<unsigned char>(before)) || before == '_')) {
                at = i - 1;
                break;
            }
        }
        const bool fileMode = !commandMode && at != std::string::npos;
        // the text after "@" (and an opening quote): a path when it starts like one
        const size_t mentionAt = at == std::string::npos ? 0 : at + (at + 1 < text.size() && text[at + 1] == '"' ? 2 : 1);
        const std::string mention = fileMode ? text.substr(mentionAt) : std::string();
        const bool pathMode = fileMode && (mention.starts_with("/") || mention == "~" || mention.starts_with("~/") || mention.starts_with("./") || mention.starts_with("../"));
        struct Row {
            std::string label, detail, insert, attach, pick, whole; // attach: a local file that goes with the message; pick: the file taken, for the ranking // whole: what tab inserts for a folder: the finished mention and a space
        };
        std::vector<Row> rows;
        auto matches = [](const std::string& hay, const std::string& needle) {
            const auto found = std::ranges::search(hay, needle, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            });
            return needle.empty() || !found.empty();
        };
        if (text != picker.dismissed && commandMode) {
            // names that start with what was typed, then names that contain it
            for (const bool prefix : {true, false}) {
                for (const auto& command : t.commands) {
                    const bool starts = command.name.starts_with(text.substr(1));
                    if (starts == prefix && matches(command.name, text.substr(1)) && rows.size() < 8) {
                        rows.push_back({"/" + command.name, command.description, "/" + command.name + " ", {}});
                    }
                }
            }
        } else if (text != picker.dismissed && fileMode && pathMode) {
            // a path typed after "@": that folder is listed (this machine or the thread's host) and filtered by the last segment
            const size_t slash = mention.rfind('/');
            const std::string typedDir = slash == std::string::npos ? "~/" : mention.substr(0, slash + 1);
            const std::string tail = slash == std::string::npos ? "" : mention.substr(slash + 1);
            std::string spec = typedDir.size() > 1 ? typedDir.substr(0, typedDir.size() - 1) : typedDir; // no trailing slash, "/" stays
            if (spec.starts_with("./") || spec.starts_with("../") || spec == "." || spec == "..") {
                spec = t.cwd + "/" + spec; // relative to the thread's folder; the host resolves the dots
            }
            const std::string key = t.host + "\n" + spec;
            picker.pathOp.check([&](std::pair<std::string, std::vector<std::pair<std::string, bool>>> got) {
                picker.pathCache[got.first] = {std::move(got.second), trace::nowMs()};
            });
            const auto cached = picker.pathCache.find(key);
            if (!picker.pathOp.isRunning() && (cached == picker.pathCache.end() || trace::nowMs() - cached->second.second > 10000)) {
                picker.pathOp.start([key, host = t.host, spec] {
                    std::vector<std::pair<std::string, bool>> entries;
                    std::string dir = spec;
                    if (host.empty()) {
                        if (dir == "~" || dir.starts_with("~/")) {
                            const char* home = homeEnv();
                            dir = (home ? std::string(home) : std::string("/")) + dir.substr(1);
                        }
                        std::error_code ec;
                        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                            std::error_code e;
                            entries.emplace_back(entry.path().filename().string(), entry.is_directory(e));
                        }
                    } else {
                        Ssh::Error error;
                        if (const auto session = Ssh::session(host, "", error)) {
                            if (dir == "~" || dir.starts_with("~/")) {
                                dir = session->realpath(".", error.message) + dir.substr(1);
                            }
                            for (auto& entry : session->list(dir, error.message)) {
                                entries.emplace_back(std::move(entry.name), entry.dir);
                            }
                        }
                    }
                    std::ranges::sort(entries, [](const auto& a, const auto& b) { return a.second != b.second ? a.second : a.first < b.first; });
                    return std::pair{key, std::move(entries)};
                });
            }
            static const std::vector<std::pair<std::string, bool>> none;
            const auto& entries = cached == picker.pathCache.end() ? none : cached->second.first;
            if (cached == picker.pathCache.end()) {
                rows.push_back({"Loading...", "", text, {}});
            } else if (entries.empty()) {
                rows.push_back({"Nothing in " + typedDir, "", text, {}});
            }
            std::vector<std::pair<double, const std::pair<std::string, bool>*>> scored;
            for (const auto& entry : entries) {
                if (entry.first.starts_with(".") && !tail.starts_with(".")) {
                    continue; // hidden entries only when asked for by a dot
                }
                if (const double s = Rank::score(entry.first, tail); s >= 0 && Rank::gaps(Rank::lower(entry.first), Rank::lower(tail)) >= 0) { // letters in order: no typo matches in a folder
                    scored.emplace_back(s, &entry);
                }
            }
            std::ranges::stable_sort(scored, [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string absolute = spec; // where a local file is read from
            if (absolute == "~" || absolute.starts_with("~/")) {
                const char* home = homeEnv();
                absolute = (home ? std::string(home) : std::string("/")) + absolute.substr(1);
            }
            if (static std::string traced; traced != text + (cached != picker.pathCache.end() ? "1" : "0")) { // to find why a path list is missing: once per text and load state
                traced = text + (cached != picker.pathCache.end() ? "1" : "0");
                trace::event("picker.path", std::format("spec={} entries={} matched={} loaded={} running={}", spec, entries.size(), scored.size(), cached != picker.pathCache.end(), picker.pathOp.isRunning()));
            }
            for (const auto& [score, entry] : scored) {
                if (rows.size() >= 8) {
                    break;
                }
                if (entry->second) { // a folder: the mention goes on into it
                    rows.push_back({entry->first + "/", typedDir, text.substr(0, mentionAt) + typedDir + entry->first + "/", {}, {}, text.substr(0, at) + mentionOf(t.agentId, typedDir + entry->first + "/") + " "});
                } else {
                    const std::string joined = typedDir + entry->first;
                    rows.push_back({entry->first, typedDir,
                                    t.host.empty() ? text.substr(0, at) : text.substr(0, at) + mentionOf(t.agentId, joined) + " ",
                                    t.host.empty() ? (absolute == "/" ? "" : absolute) + "/" + entry->first : std::string()});
                }
            }
        } else if (text != picker.dismissed && fileMode) {
            const std::string key = t.host + "\n" + t.cwd;
            picker.op.check([&](std::pair<std::string, std::vector<std::string>> got) {
                picker.cache[got.first] = {std::move(got.second), trace::nowMs()};
            });
            // a list is kept per folder: shown at once, and read again in the background when old
            const auto cached = picker.cache.find(key);
            if (!picker.op.isRunning() && (cached == picker.cache.end() || trace::nowMs() - cached->second.second > 20000)) {
                picker.op.start([key, host = t.host, cwd = t.cwd] { return std::pair{key, projectFiles(host, cwd)}; });
            }
            static const std::vector<std::string> none;
            const auto& files = cached == picker.cache.end() ? none : cached->second.first;
            // a host's first list takes a while: say so, rather than showing nothing
            if (cached == picker.cache.end()) {
                rows.push_back({"Loading files...", "", text, {}});
            } else if (files.empty()) {
                rows.push_back({"No files found in this folder", "", text, {}});
            }
            // ranked once per query and list, not every frame: the file name first, a slip still matches, past picks ahead
            const std::string query = at + 1 < text.size() && text[at + 1] == '"' ? text.substr(at + 2) : text.substr(at + 1);
            static std::string lastQuery, lastKey;
            static double lastRead = -2;
            static std::vector<std::string> best;
            const double read = cached == picker.cache.end() ? -1 : cached->second.second;
            if (query != lastQuery || key != lastKey || read != lastRead) {
                lastQuery = query;
                lastKey = key;
                lastRead = read;
                const auto past = data.picks.find(key);
                const long long now = std::time(nullptr);
                std::vector<std::pair<double, const std::string*>> scored;
                for (const auto& file : files) {
                    double s = Rank::score(file, query);
                    if (s < 0) {
                        continue;
                    }
                    if (past != data.picks.end()) {
                        for (const auto& [path, count, last] : past->second) {
                            if (path == file) {
                                s += std::min(count, 10) * 20.0 / (1.0 + static_cast<double>(now - last) / 86400.0 / 14.0);
                            }
                        }
                    }
                    scored.emplace_back(s, &file);
                }
                const size_t top = std::min<size_t>(8, scored.size());
                std::ranges::partial_sort(scored, scored.begin() + static_cast<std::ptrdiff_t>(top),
                                          [](const auto& a, const auto& b) { return a.first > b.first; });
                best.clear();
                for (size_t i = 0; i < top; ++i) {
                    best.push_back(*scored[i].second);
                }
            }
            for (const auto& file : best) {
                if (rows.size() < 8) {
                    // shortcut: a file on another machine stays a "@path" in the text for the agent to read
                    rows.push_back({file.substr(file.find_last_of('/') + 1), file,
                                    t.host.empty() ? text.substr(0, at) : text.substr(0, at) + mentionOf(t.agentId, file) + " ",
                                    t.host.empty() ? t.cwd + "/" + file : std::string(), file});
                }
            }
        }
        // to find why a picker is missing: once per text that ends in "@" or has a mention open
        if (static std::string seen; (fileMode || text.ends_with("@")) && seen != text) {
            seen = text;
            const bool loaded = picker.cache.contains(t.host + "\n" + t.cwd);
            const char* reason = commandMode                 ? "command"
                                 : text == picker.dismissed  ? "dismissed"
                                 : !fileMode                 ? "not-a-mention"
                                 : !loaded                   ? "loading"
                                 : rows.empty()              ? "no-match"
                                                             : "files";
            trace::event("picker.trigger", std::format("at={} prev={} shown={} reason={}", text.size() - 1,
                                                        text.size() > 1 ? text[text.size() - 2] : '^', !rows.empty(), reason));
        }
        if (!rows.empty()) {
            picker.selected = std::clamp(picker.selected + (ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : 0) -
                                             (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? 1 : 0),
                                         0, static_cast<int>(rows.size()) - 1);
            const bool tab = ImGui::IsKeyPressed(ImGuiKey_Tab) && !ImGui::GetIO().KeyShift; // tab takes the row too, and adds a space after it
            int accept = send ? picker.selected : tab ? picker.selected : -1; // enter takes the row, it does not send
            send = false;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                picker.dismissed = text;
            }
            // a list over the box's top edge; it must not take the keyboard from the input
            const float line = ImGui::GetTextLineHeight();
            const float height =
                static_cast<float>(rows.size()) * (line + 10 + ImGui::GetStyle().ItemSpacing.y) + 14;
            ImGui::SetNextWindowPos(ImVec2(boxAt.x, boxAt.y - height - 6));
            ImGui::SetNextWindowSize(ImVec2(width, height));
            ImGui::PushStyleColor(ImGuiCol_WindowBg, colors.mantle);
            ImGui::PushStyleColor(ImGuiCol_Border, colors.surface1);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1)); // one row is a short window
            ImGui::Begin("##picker", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoMove);
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow()); // giving the field the keyboard raised its window over the list
            for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
                const ImVec2 at = ImGui::GetCursorPos();
                if (rowButton(("##pick" + std::to_string(i)).c_str(), i == picker.selected, line + 8)) {
                    accept = i;
                }
                const ImVec2 next = ImGui::GetCursorPos();
                ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 4));
                ImGui::TextUnformatted(rows[i].label.c_str());
                ImGui::SameLine(0, 14);
                ImGui::TextColored(colors.overlay1, "%s", rows[i].detail.substr(0, 70).c_str());
                ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
                ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
            }
            ImGui::End();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);
            if (accept >= 0) {
                if (!rows[accept].attach.empty()) {
                    attachments.push_back(rows[accept].attach);
                }
                if (!rows[accept].pick.empty()) {
                    recordPick(t.host + "\n" + t.cwd, rows[accept].pick);
                }
                picker.replace = tab && !rows[accept].whole.empty() ? rows[accept].whole : rows[accept].insert;
                // tab leaves a space after it, unless the row goes on into a folder or is only a placeholder
                if (tab && accept == picker.selected && *picker.replace != text && !picker.replace->empty() &&
                    !picker.replace->ends_with(' ') && !picker.replace->ends_with('/')) {
                    *picker.replace += ' ';
                }
                picker.selected = 0;
                focusInput = true; // a click on a row took the keyboard
            }
        } else {
            picker.selected = 0;
        }
    }
    if (!input[0] && !t.watching()) {
        const ImVec2 after = ImGui::GetCursorPos();
        const ImVec2 pad(0, 0);
        ImGui::SetCursorPos(ImVec2(inputAt.x + pad.x, inputAt.y + pad.y));
        ImGui::TextColored(colors.overlay1, "%s", (def ? "Message " + def->name + " agent" : std::string("Message agent")).c_str());
        ImGui::SetCursorPos(after);
    }

    // attach: pictures and files, picked here or dropped on the window
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    // the glyph (not its square) lines up with the text above
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() - (button - ImGui::CalcTextSize(icon::paperclip()).x) * 0.5f);
    if (ImGui::Button(icon::paperclip(), ImVec2(button, button))) {
        imshell::OpenDialog({.multiple = true}, [this](const std::vector<std::string>& paths) {
            trace::act("attach-file", std::format("files={} via=paperclip", paths.size()));
            attachments.insert(attachments.end(), paths.begin(), paths.end());
            imshell::requestFrames();
        });
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered()) {
        tip("Attach a picture or a file");
    }
    ImGui::SameLine();
    // how full the agent's context is, at the left of the row
    if (t.contextSize > 0) {
        const int percent = static_cast<int>(100 * t.contextUsed / t.contextSize);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(percent >= 80 ? colors.yellow : colors.overlay1, "%d%% context", percent);
        if (ImGui::IsItemHovered()) {
            const std::string spent = t.cost >= 0 ? std::format("\n${:.2f} so far", t.cost) : "";
            tip("%lldk of %lldk tokens%s", t.contextUsed / 1000, t.contextSize / 1000, spent.c_str());
        }
        ImGui::SameLine();
    }
    // "<agent> <model> <effort>": the picker
    const acp::ConfigOption* model = optionOf(t, "model");
    const acp::ConfigOption* effort = optionOf(t, "thought_level");
    std::string label = model ? currentName(model) : def ? def->name : t.agentId;
    // the model button: its padding, the agent's mark, a gap, the label
    constexpr float chipPad = 7, chipIcon = 16, chipGap = 6;
    // what the row leaves for the label: the send button and a mode icon keep their place. a long
    // one drops the effort first, then loses its end
    const float fit = ImGui::GetWindowContentRegionMax().x - ImGui::GetCursorPosX() - button -
                      2 * ImGui::GetStyle().ItemSpacing.x - 36 - (2 * chipPad + chipIcon + chipGap);
    // the effort is a smaller, quieter word after the model
    const float effortSize = ImGui::GetFontSize() * 0.8f;
    constexpr float effortGap = 8;
    const std::string effortName = effort ? currentName(effort) : "";
    const float effortWidth = effortName.empty() ? 0 : ImGui::GetFont()->CalcTextSizeA(effortSize, FLT_MAX, 0, effortName.c_str()).x;
    const bool showEffort = !effortName.empty() && ImGui::CalcTextSize(label.c_str()).x + effortGap + effortWidth <= fit;
    if (ImGui::CalcTextSize(label.c_str()).x > fit) {
        while (!label.empty() && ImGui::CalcTextSize((label + "...").c_str()).x > fit) {
            do {
                label.pop_back();
            } while (!label.empty() && (label.back() & 0xC0) == 0x80); // a whole character
        }
        label += "...";
    }
    const float modelWidth = ImGui::CalcTextSize(label.c_str()).x;
    const float labelWidth = modelWidth + (showEffort ? effortGap + effortWidth : 0) + 2 * chipPad + chipIcon + chipGap;
    // the permission mode, beside the picker: it decides what the agent may do unasked.
    // the ones that let it do anything stand out
    const acp::ConfigOption* mode = optionOf(t, "mode");
    std::string modeLabel = mode ? currentName(mode) : "";
    const bool risky = mode && (riskyMode(modeLabel) || riskyMode(mode->currentValue.get<std::string>()));
    if (!modeLabel.empty()) {
        const std::string glyph = risky ? icon::triangle_exclamation() : icon::shield_halved();
        // where there is no room for its name (a narrow window, the context meter): the icon only
        const float free = ImGui::GetWindowContentRegionMax().x - ImGui::GetCursorPosX() - labelWidth - button - 40;
        modeLabel = ImGui::CalcTextSize((glyph + "  " + modeLabel).c_str()).x + 8 > free ? glyph : glyph + "  " + modeLabel;
    }
    const float modeWidth = modeLabel.empty() ? 0 : ImGui::CalcTextSize(modeLabel.c_str()).x + 8 +
                                                        ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - labelWidth - button -
                         ImGui::GetStyle().ItemSpacing.x - modeWidth);
    if (!modeLabel.empty()) {
        // level with the buttons beside it: the text drawn in the middle of a button-high
        // area (a selectable would follow the line's text offset and sit lower)
        const ImVec2 chipSize(modeWidth - ImGui::GetStyle().ItemSpacing.x, button);
        const bool clicked = ImGui::InvisibleButton("##mode", chipSize);
        const ImVec2 chipAt = ImGui::GetItemRectMin();
        const bool chipHot = ImGui::IsItemHovered();
        if (chipHot) {
            ImGui::GetWindowDrawList()->AddRectFilled(chipAt, ImVec2(chipAt.x + chipSize.x, chipAt.y + chipSize.y),
                                                      ImGui::GetColorU32(colors.surface0), Round::Row);
        }
        ImGui::GetWindowDrawList()->AddText(
            ImVec2(chipAt.x + 4, chipAt.y + (chipSize.y - ImGui::GetTextLineHeight()) * 0.5f),
            ImGui::GetColorU32(risky ? colors.peach : chipHot ? colors.text : colors.overlay1), modeLabel.c_str());
        if (ImGui::IsItemHovered()) {
            tip("%s: permission mode (shift+tab to change)", currentName(mode).c_str());
        }
        if (clicked) {
            devOpenModels = true; // the picker, where modes are listed
        }
        ImGui::SameLine();
    }
    // shift+tab in the input: the next mode
    if (mode && !mode->options.empty() && ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) &&
        ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_Tab)) {
        // the modes that allow everything are left out: only the picker turns them on
        std::vector<const acp::ConfigOptionValue*> safe;
        for (const auto& choice : mode->options) {
            if (!riskyMode(choice.name) && !riskyMode(choice.value)) {
                safe.push_back(&choice);
            }
        }
        const std::string now = mode->currentValue.get<std::string>();
        size_t at = 0;
        while (at < safe.size() && safe[at]->value != now) {
            ++at;
        }
        if (!safe.empty()) { // from a risky mode (not in the list): the first safe one
            t.setConfig(mode->id, safe[at < safe.size() ? (at + 1) % safe.size() : 0]->value);
        }
    }
    // the agent's mark and the model: plain until hovered (or open), then a rounded background
    {
        const ImVec2 chip(labelWidth, button);
        const bool clicked = ImGui::InvisibleButton("##models", chip);
        const ImVec2 at = ImGui::GetItemRectMin();
        const bool lit = ImGui::IsItemHovered() || ImGui::IsPopupOpen("models");
        ImDrawList* draw = ImGui::GetWindowDrawList();
        if (lit) {
            draw->AddRectFilled(at, ImVec2(at.x + chip.x, at.y + chip.y), ImGui::GetColorU32(colors.surface0),
                                Round::Row);
        }
        agentIconAt(t.agentId, ImVec2(at.x + chipPad, std::floor(at.y + (button - chipIcon) * 0.5f)), chipIcon);
        draw->AddText(ImVec2(at.x + chipPad + chipIcon + chipGap, at.y + (button - ImGui::GetTextLineHeight()) * 0.5f),
                      ImGui::GetColorU32(lit ? colors.text : colors.subtext1), label.c_str());
        if (showEffort) {
            draw->AddText(ImGui::GetFont(), effortSize,
                          ImVec2(at.x + chipPad + chipIcon + chipGap + modelWidth + effortGap,
                                 at.y + (button - effortSize) * 0.5f),
                          ImGui::GetColorU32(colors.overlay1), effortName.c_str());
        }
        if (clicked) {
            t.wake(); // the models and modes come from the agent
            ImGui::OpenPopup("models");
        }
    }
    if (std::exchange(devOpenModels, false)) {
        t.wake();
        ImGui::OpenPopup("models");
    }
    // above the button, right edges aligned; plain panes, not the composer's rounded box
    // kept inside the window when it is narrower than the popup
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float popupWidth = std::min(480.0f, viewport->WorkSize.x - 16);
    ImGui::SetNextWindowSize(ImVec2(popupWidth, 0));
    ImGui::SetNextWindowPos(ImVec2(std::clamp(ImGui::GetItemRectMax().x, viewport->WorkPos.x + 8 + popupWidth,
                                              viewport->WorkPos.x + viewport->WorkSize.x - 8),
                                   ImGui::GetItemRectMin().y - 8),
                            ImGuiCond_Always, ImVec2(1, 1));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6); // three lists side by side: thin bars
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    const bool modelsOpen = ImGui::BeginPopup("models");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (modelsOpen) {
        static char filter[64] = {};
        // models of this thread's agent (which is fixed once it starts: new threads pick theirs in the title bar); its other settings
        ImGui::BeginChild("models", ImVec2(ImGui::GetContentRegionAvail().x * 0.6f, 300));
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##filter", icon::label(icon::magnifying_glass(), "  Search models").c_str(), filter,
                                 sizeof(filter));
        if (model) {
            choices(t, *model, filter);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
            ImGui::TextWrapped("%s", t.starting() ? "Loading models..." : "This agent offers no models");
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("settings", ImVec2(0, 300));
        for (const auto& option : t.config) {
            if (&option == model || option.type != "select" || !option.currentValue.is_string()) {
                continue;
            }
            ImGui::TextColored(colors.subtext0, "%s", option.name.c_str());
            choices(t, option);
            ImGui::Spacing();
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SameLine();
    // send (or stop): a filled circle, lit when there is something to send
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##send", ImVec2(button, button));
    const bool uploading = attachmentsUploading();
    // text or a file, once the files are on the host: Enter and this button alike
    const bool canSend = (input[0] || !attachments.empty()) && !uploading;
    const bool ready = t.busy() || canSend;
    const ImVec4 fill = t.busy() ? colors.red : ready ? colors.blue : colors.surface1;
    const ImVec2 centre(at.x + button * 0.5f, at.y + button * 0.5f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(centre, button * 0.5f,
                          ImGui::GetColorU32(ImGui::IsItemHovered() && ready
                                                 ? ImVec4(fill.x, fill.y, fill.z, 0.85f)
                                                 : fill));
    const char* glyph = t.busy() ? icon::stop() : icon::arrow_up();
    const ImVec2 size = ImGui::CalcTextSize(glyph);
    draw->AddText(ImVec2(centre.x - size.x * 0.5f, centre.y - size.y * 0.5f),
                  ImGui::GetColorU32(ready ? colors.crust : colors.overlay1), glyph);
    if (ImGui::IsItemHovered()) {
        tip("%s", t.busy() ? "Stop" : uploading ? "Waiting for the files to upload (remove one to skip it)" : "Send (Enter)");
    }
    if (pressed && t.busy()) {
        t.cancel();
    }
    send |= pressed && !t.busy();
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    if (send && canSend) { // while a turn runs this queues
        shownRevision = -3; // what was sent comes into view
        if (!t.host.empty()) { // the copies already on the host: the message only names them
            std::map<std::string, std::string> copies;
            for (const auto& path : attachments) {
                if (const auto up = uploads.find(t.host + "\n" + path); up != uploads.end() && up->second.state == Upload::State::Done) {
                    copies[path] = up->second.remote;
                }
            }
            t.preUploaded(copies);
        }
        t.send(input, std::exchange(attachments, {}));
        input[0] = 0;
        focusInput = true;
    }
}

const Thread* App::shownThread() const {
    return current >= 0 && current < static_cast<int>(data.threads.size()) ? data.threads[current].get() : nullptr;
}

bool App::remoteComposer() const {
    const Thread* t = shownThread();
    return t && !t->host.empty();
}

// a file just added has no entry yet: it counts as uploading. a failed one does not (its chip says why)
bool App::attachmentsUploading() const {
    const Thread* t = shownThread();
    if (!t || t->host.empty()) {
        return false;
    }
    return std::ranges::any_of(attachments, [&](const std::string& path) {
        const auto it = uploads.find(t->host + "\n" + path);
        return it == uploads.end() || it->second.state == Upload::State::Queued || it->second.state == Upload::State::Sending;
    });
}

// attachments on a host are copied there one batch at a time, off the ui thread, from the moment
// they are added; what the shown thread sends then only names the copies
void App::attachPoll() {
    uploadOp.check([this](Uploads done) {
        for (auto& [key, upload] : done) {
            if (const auto it = uploads.find(key); it != uploads.end()) {
                it->second = std::move(upload);
            }
        }
        imshell::requestFrames();
    });
    // removed or sent: forgotten, so the same file added again is copied again (it may have changed)
    for (auto it = uploads.begin(); it != uploads.end();) {
        const std::string path = it->first.substr(it->first.find('\n') + 1);
        if (it->second.state != Upload::State::Sending && std::ranges::find(attachments, path) == attachments.end()) {
            it = uploads.erase(it);
        } else {
            ++it;
        }
    }
    const Thread* t = shownThread();
    if (!t || t->host.empty()) {
        return;
    }
    const std::string prefix = t->host + "\n";
    for (const auto& path : attachments) {
        uploads.try_emplace(prefix + path);
    }
    if (uploadOp.isRunning()) {
        return;
    }
    std::vector<std::string> due;
    for (auto& [key, upload] : uploads) {
        if (upload.state == Upload::State::Queued && key.starts_with(prefix)) {
            upload.state = Upload::State::Sending;
            due.push_back(key);
        }
    }
    if (due.empty()) {
        return;
    }
    trace::act("attach-upload", std::format("host={} files={}", t->host, due.size()));
    uploadOp.start([host = t->host, due, stamp = std::chrono::steady_clock::now().time_since_epoch().count()] {
        Uploads out;
        Ssh::Error sshError;
        const auto session = Ssh::session(host, "", sshError);
        long long n = 0;
        for (const auto& key : due) {
            const std::filesystem::path path(key.substr(host.size() + 1));
            Upload upload;
            std::error_code ec;
            std::string failed;
            if (std::filesystem::file_size(path, ec) > 20'000'000 || ec) {
                failed = ec ? "cannot read it" : "over 20 MB";
            } else if (!session) {
                failed = sshError.message;
            } else {
                std::ifstream in(path, std::ios::binary);
                const std::string bytes((std::istreambuf_iterator<char>(in)), {});
                const std::string remote = Remote::uploadPath(path.filename().string(), stamp + n++);
                if (session->write(remote, bytes, failed)) {
                    upload.state = Upload::State::Done;
                    upload.remote = remote;
                }
            }
            if (upload.state != Upload::State::Done) {
                upload.state = Upload::State::Failed;
                upload.error = failed;
            }
            out.emplace_back(key, std::move(upload));
        }
        if (session) { // old uploads: the folder would only grow
            std::string ignored;
            auto lines = session->exec(Remote::cleanUploadsCommand(), nullptr, ignored);
            for (std::string line; lines && lines->readLine(line);) {
            }
        }
        return out;
    });
}

bool App::imageFile(const std::string& path) {
    std::string ext = std::filesystem::path(path).extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return std::tolower(c); });
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" || ext == ".bmp";
}

float App::attachedStrip() const {
    if (attachments.empty()) {
        return 0;
    }
    // pictures are thumbnails, any other file a one-line chip: only pictures make the row tall.
    // on a host every file is a chip with its path there
    return (!remoteComposer() && std::ranges::any_of(attachments, imageFile) ? 56.0f : ImGui::GetFrameHeight()) + 8;
}

// what will go with the next message: a strip of tiles above the composer, a picture as its
// thumbnail, any other file as its name; each removable. attachedStrip() tall, so the layout can
// make room for it and keep the composer where it was
void App::attachedRows(float left) {
    if (attachments.empty()) {
        return;
    }
    const Colors colors = themeColors();
    const float size = attachedStrip() - 8;
    const bool remote = remoteComposer();
    const std::string host = remote ? shownThread()->host : std::string();
    int drop = -1;
    ImGui::SetCursorPosX(left + 8);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    float x = origin.x;
    for (size_t i = 0; i < attachments.size(); ++i) {
        const std::string& path = attachments[i];
        auto found = thumbs.find(path);
        if (found == thumbs.end()) { // decoded once; shortcut: textures are never freed, a few small ones per session
            Thumb thumb;
            std::error_code ec;
            const auto bytes = std::filesystem::file_size(path, ec);
            if (!ec && bytes < (24u << 20)) {
                if (!remote && imageFile(path)) {
                    std::ifstream in(path, std::ios::binary);
                    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    thumb.tex = upload ? imshell::LoadTexture(data.data(), data.size(), upload, &thumb.w, &thumb.h) : ImTextureID{};
                }
            }
            found = thumbs.emplace(path, thumb).first;
        }
        const Thumb& thumb = found->second;
        std::string name = std::filesystem::path(path).filename().string();
        ImVec4 nameColor = colors.subtext0;
        std::string shown = path; // the tooltip
        if (remote) { // the path on the host once it is there, never the local file
            const auto up = uploads.find(host + "\n" + path);
            if (up != uploads.end() && up->second.state == Upload::State::Done) {
                name = shown = up->second.remote;
            } else if (up != uploads.end() && up->second.state == Upload::State::Failed) {
                name += ": not uploaded (" + up->second.error + ")";
                nameColor = colors.red;
                shown = name;
            } else {
                name = "Uploading " + name + "...";
                shown = name;
            }
        }
        const float width = thumb.tex && thumb.h > 0
                                ? std::clamp(size * static_cast<float>(thumb.w) / static_cast<float>(thumb.h), 28.0f, 140.0f)
                                : std::min(remote ? 420.0f : 200.0f, ImGui::CalcTextSize(name.c_str()).x + 62);
        const float height = thumb.tex ? size : std::min(size, ImGui::GetFrameHeight()); // a file is a chip, not a picture-sized tile
        const ImVec2 lo(x, origin.y + (size - height) / 2), hi(x + width, lo.y + height);
        ImGui::PushID(static_cast<int>(1000 + i));
        ImGui::SetCursorScreenPos(lo);
        ImGui::SetNextItemAllowOverlap(); // the remove button sits on top of it
        ImGui::InvisibleButton("tile", ImVec2(width, height));
        if (ImGui::IsItemHovered()) {
            tip("%s", shown.c_str());
        }
        draw->AddRectFilled(lo, hi, ImGui::GetColorU32(colors.surface0), Round::Row);
        if (thumb.tex) {
            draw->AddImageRounded(thumb.tex, lo, hi, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, Round::Row);
        } else {
            draw->AddText(ImVec2(lo.x + 10, lo.y + (height - ImGui::GetTextLineHeight()) / 2), ImGui::GetColorU32(colors.overlay1),
                          icon::paperclip());
            draw->PushClipRect(lo, ImVec2(hi.x - 22, hi.y), true);
            draw->AddText(ImVec2(lo.x + 30, lo.y + (height - ImGui::GetTextLineHeight()) / 2), ImGui::GetColorU32(nameColor),
                          name.c_str());
            draw->PopClipRect();
        }
        // the remove button: a dot in the corner
        const ImVec2 corner(hi.x - 11, lo.y + (thumb.tex ? 11.0f : height / 2));
        ImGui::SetCursorScreenPos(ImVec2(corner.x - 9, corner.y - 9));
        if (ImGui::InvisibleButton("drop", ImVec2(18, 18))) {
            drop = static_cast<int>(i);
        }
        draw->AddCircleFilled(corner, 9, ImGui::GetColorU32(ImGui::IsItemHovered() ? colors.surface2 : colors.crust));
        const ImVec2 cross = ImGui::CalcTextSize(icon::xmark());
        draw->AddText(ImVec2(corner.x - cross.x / 2, corner.y - cross.y / 2), ImGui::GetColorU32(colors.text), icon::xmark());
        ImGui::PopID();
        x += width + 8;
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + attachedStrip() - ImGui::GetStyle().ItemSpacing.y)); // the dummy adds its spacing
    ImGui::Dummy(ImVec2(0, 0));
    if (drop >= 0) {
        attachments.erase(attachments.begin() + drop);
        imshell::requestFrames();
    }
}

void App::statusLine(Thread& t, float left) {
    const Colors colors = themeColors();
    // the repository's state, refreshed while this thread is shown
    const std::string key = t.host + "\n" + t.cwd;
    const long long now = static_cast<long long>(ImGui::GetTime() * 1000);
    gitOp.check([&](std::pair<std::string, Git::Status> got) {
        gitFor = got.first;
        git = got.second;
    });
    // read again when the folder was said to change (at most twice a second), else every few seconds, not while in the background
    const bool poll = !watching() && now - gitAt > 5000 && !ImGui::GetIO().AppFocusLost;
    const bool changed = gitDirty && now - gitAt > 500;
    if (gitDirty && !changed) {
        imshell::requestFrames(); // the pause is not over yet
    }
    if (!gitOp.isRunning() && (gitFor != key || changed || poll)) {
        gitAt = now;
        gitDirty = false;
        gitOp.start([key, host = t.host, cwd = t.cwd] { return std::pair{key, Git::status(host, cwd)}; });
    }
    // where it works: click to pick another project
    ImGui::SetCursorPosX(left);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface0);
    ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Round::Row);
    // the folder, short: ~ for the home folder, the last two parts when it is still long
    std::string where = t.cwd;
    if (const char* home = homeEnv(); t.host.empty() && home && where.starts_with(home)) {
        where.replace(0, std::string(home).size(), "~");
    }
    if (where.size() > 44) {
        const size_t cut = where.rfind('/', where.rfind('/') - 1);
        where = ".../" + where.substr(cut + 1);
    }
    if (ImGui::Button((std::string(t.host.empty() ? icon::folder() : icon::server()) + "  " +
                       (t.host.empty() ? "" : t.host + ":") + where + "  " + icon::chevron_down() + "##where")
                          .c_str())) {
        ImGui::OpenPopup("projects");
    }
    if (ImGui::IsItemHovered()) {
        tip("%s", t.cwd.c_str());
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    projectPopup();
    if (gitFor == key && git.repo) {
        ImGui::SameLine(0, 16);
        ImGui::AlignTextToFramePadding();
        // click: the history, as a graph
        // the same flat buttons as the folder's: one hover look and one radius for all three
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface0);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, colors.surface1);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, Round::Row);
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        if (ImGui::Button(std::format("{}  {}##history", icon::code_branch(), git.branch).c_str())) {
            graphOpen(t);
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            tip("See the history");
        }
        if (git.changed > 0) {
            // click: what changed, file by file
            ImGui::SameLine(0, 4);
            ImGui::PushStyleColor(ImGuiCol_Text, colors.yellow);
            if (ImGui::Button(std::format("{} changed##changes", git.changed).c_str())) {
                dockOpen(t);
            }
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                tip("See what changed");
            }
        }
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(3);
        // before the first message: work in this checkout, or in a worktree of its own
        if (t.items.empty() && t.root.empty()) {
            // on the same line when there is room for it, else under the folder
            const std::string label = icon::label(icon::code_fork(), t.wantWorktree ? "  New worktree" : "  Current checkout");
            const float room = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - ImGui::GetItemRectMax().x;
            if (room > ImGui::CalcTextSize(label.c_str()).x + 40) {
                ImGui::SameLine(0, 16);
            } else {
                ImGui::SetCursorPosX(left);
            }
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colors.surface0);
            ImGui::PushStyleColor(ImGuiCol_Text, t.wantWorktree ? colors.blue : colors.subtext0);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
            if (ImGui::Button(label.c_str())) {
                t.setWorktree(!t.wantWorktree);
            }
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered()) {
                tip("%s", t.wantWorktree
                                            ? "The first message makes a worktree on a new branch and works there"
                                            : "Works in the project's folder. Click to use a worktree of its own");
            }
        } else if (!t.root.empty()) {
            ImGui::SameLine(0, 16);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(colors.overlay1, "%s", icon::label(icon::code_fork(), "  worktree").c_str());
        }
    }
}

// the thread in a window of its own that never scrolls: only the transcript inside it does, so
// the composer and the line under it stay put
// the conversation's side padding: a fixed size, so nothing shifts when the panel is resized
constexpr float kPanelPad = Theme::Spacing::XL;
// the paddings of the panel being drawn: against the window edge the main window's own padding already counts for
// part of it (the sidebar side and the files side are panels, which have none)
struct Pads {
    float left, right;
};
static Pads panelPads() {
    const float own = ImGui::GetStyle().WindowPadding.x;
    const float edge = ImGui::GetMainViewport()->WorkSize.x;
    const ImVec2 at = ImGui::GetWindowPos();
    return {at.x <= own + 1 ? kPanelPad - own : kPanelPad, at.x + ImGui::GetWindowWidth() >= edge - own - 1 ? kPanelPad - own : kPanelPad};
}

// the project and the title: where they go on the title bar, set here and drawn once the layout is known
void App::threadHeader(const Thread& t) {
    const Pads pads = panelPads();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    crumb.on = true;
    crumb.left = at.x + pads.left;
    crumb.right = at.x + ImGui::GetContentRegionAvail().x - pads.right;
    crumb.project = std::filesystem::path(t.projectDir()).filename().string();
    crumb.title = t.title.empty() ? "New thread" : t.title;
    crumb.note = (linkBusy && linkHost == t.host) ? "Reconnecting to " + t.host + "..."
                 : t.reconnecting()               ? "Reconnecting..."
                 : t.refreshing()                 ? "Updating..."
                                                  : "";
}

void App::threadView(Thread& t) {
    threadHeader(t);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10); // the first row under the title bar, a small fixed gap
    ImGui::BeginChild("thread-view", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    threadBody(t);
    if (ImGui::GetScrollMaxX() > 0) {
        ImGui::SetScrollX(0); // the reach of the transcript over the padding is not a place to scroll to
    }
    ImGui::EndChild();
}

void App::threadBody(Thread& t) {
    if (t.wantsReconnect()) {
        trace::event("agent.reconnect", std::format("host={} reason=link-back", t.host));
        t.wake(); // the host answers again: the agent resumes now, not on the next message
    }
    t.markRead(); // it is being looked at
    // a saved thread on this machine that stays open for a moment starts its agent: it can take ten
    // seconds to come up, and that then overlaps with reading and writing. a thread only passed
    // over while browsing the list starts nothing
    {
        static const Thread* shown = nullptr;
        static std::chrono::steady_clock::time_point since;
        static bool seen = false; // the first frame with something to read, and the first that can be typed in
        static bool typable = false;
        static std::set<const Thread*> warmed;
        const auto now = std::chrono::steady_clock::now();
        if (shown != &t) {
            warmed.erase(shown);
            shown = &t;
            since = now;
            seen = typable = false;
            imshell::requestFrames(std::chrono::milliseconds(1200)); // the dwell below is checked per frame: an idle app draws none
        } else if (now - since > (t.sessionId.empty() ? std::chrono::milliseconds(300) : std::chrono::seconds(1)) && !t.hasAgent() &&
                   t.host.empty() && (!t.sessionId.empty() || t.title.empty()) &&
                   warmed.insert(&t).second) {
            trace::event("warm-on-dwell", t.title.substr(0, 24));
            t.wake();
        }
        const auto took = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count(); };
        if (!seen && !t.items.empty()) {
            seen = true;
            trace::event("thread.items-visible", std::format("{} items {:.0f} ms after it was shown", t.items.size(), took()));
        }
        if (!typable && t.hasAgent() && !t.starting() && !t.busy()) {
            typable = true;
            trace::event("thread.agent-ready", std::format("{:.0f} ms after it was shown", took()));
        }
    }
    // typing starts the agent, so its start-up overlaps with writing the message
    static std::set<const Thread*> woken;
    if (input[0] == 0) {
        woken.erase(&t);
    } else if (!t.hasAgent() && woken.insert(&t).second) {
        t.wake();
    }
    const Colors colors = themeColors();
    const AcpAgentDef* def = AcpAgents::find(t.agentId);
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const Pads pads = panelPads();
    const float width = avail.x - pads.left - pads.right; // fills the panel between its fixed paddings
    const float left = pads.left;
    const float composerHeight = composerInputHeight(input, width) + ImGui::GetFrameHeight() + kComposerChrome;

    if (t.items.empty() && !t.busy() && (t.sessionId.empty() || t.newSession())) {
        // nothing said yet (a saved thread is on its way: its composer stays at the bottom): the question and the composer in the middle
        const std::string name = std::filesystem::path(t.cwd).filename().string();
        const std::string ask = "What should we build in " + name + "?";
        const float room = attachedStrip(); // the strip goes in above the composer, which stays (asked before the big font: it sets the frame height)
        ImGui::PushFont(nullptr, 24.0f);
        // a third of the way down, or centred when the area is short (a tall terminal)
        const float block = composerHeight + 90;
        ImGui::SetCursorPos(ImVec2(left,
                                   std::max(0.0f, std::min(avail.y * 0.36f, (avail.y - block) * 0.5f) - room)));
        ImGui::TextUnformatted(ask.c_str());
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::L));
        attachedRows(left);
        ImGui::SetCursorPosX(left);
        composer(t, width);
        statusLine(t, left); // no start-up progress here: it shows once a message is going
        return;
    }

    const float queued =
        static_cast<float>(t.queue.size()) * ImGui::GetFrameHeightWithSpacing() + attachedStrip();
    // cmd+f: a find bar over the transcript; enter and shift+enter step through the hits
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) {
        find.open = find.focus = true;
    }
    if (find.open) {
        const auto lower = [](std::string s) {
            std::ranges::transform(s, s.begin(), [](unsigned char c) { return std::tolower(c); });
            return s;
        };
        const std::string q = lower(find.query);
        find.hits.clear();
        for (size_t i = 0; !q.empty() && i < t.items.size(); ++i) {
            const Item& it = t.items[i];
            if (lower(it.text).find(q) != std::string::npos || lower(it.toolTitle).find(q) != std::string::npos ||
                lower(it.toolOutput).find(q) != std::string::npos) {
                find.hits.push_back(i);
            }
        }
        ImGui::Indent(left);
        if (std::exchange(find.focus, false)) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(std::min(320.0f, width - 140));
        const bool typed = ImGui::InputTextWithHint("##find", icon::label(icon::magnifying_glass(), "  Find in thread").c_str(), find.query,
                                                    sizeof(find.query));
        const bool active = ImGui::IsItemActive() || ImGui::IsItemFocused();
        const int count = static_cast<int>(find.hits.size());
        if (typed) {
            find.at = 0;
            find.jump = count > 0;
        }
        if (active && count > 0 && ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            find.at = (find.at + (ImGui::GetIO().KeyShift ? count - 1 : 1)) % count;
            find.jump = true;
            find.focus = true; // enter leaves the field: back into it
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        if (q.empty()) {
            ImGui::TextColored(colors.overlay0, " ");
        } else if (count == 0) {
            ImGui::TextColored(colors.peach, "No match");
        } else {
            ImGui::TextColored(colors.overlay1, "%d of %d", std::min(find.at, count - 1) + 1, count);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton(icon::label(icon::xmark(), "##find-close").c_str()) || (active && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
            find.open = false;
            find.query[0] = 0;
            find.hits.clear();
        }
        ImGui::Unindent(left);
        // a hit inside folded tool calls opens them
        if (find.jump && find.at < count) {
            const size_t hit = find.hits[find.at];
            for (size_t i = 0; i < t.items.size();) {
                size_t end = i;
                while (end < t.items.size() && foldable(t.items[end])) {
                    ++end;
                }
                if (end - i >= 3 && hit >= i && hit < end) {
                    openGroups[&t].insert(i);
                }
                i = std::max(end, i + 1);
            }
        }
    } else {
        find.hits.clear();
    }
    // a composer taller than its one-box minimum grows over the end of the transcript rather than
    // shrinking it, so the text above does not move while typing (shortcut: not with queued rows or files)
    const float grown = queued > 0 ? 0.0f : composerHeight - (composerInputHeight("", width) + ImGui::GetFrameHeight() + kComposerChrome);
    // the scrollbar is a thin strip at the panel's edge, in the margin beside the text: the child reaches
    // over the window's padding to the pad the others keep, so the text is not narrowed by it (or pushed
    // past it, which let the transcript scroll sideways)
    const float reach = std::max(0.0f, Theme::Spacing::XL - pads.right);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8);
    // back to a thread: its transcript opens where it was left (this frame, not the next)
    const bool restoredNow = restoreScroll.has_value();
    if (restoreScroll) {
        ImGui::SetNextWindowScroll(ImVec2(0, *std::exchange(restoreScroll, std::nullopt)));
    }
    ImGui::BeginChild("transcript", ImVec2(ImGui::GetContentRegionAvail().x + reach,
                                           -(composerHeight - grown + Theme::Spacing::L + queued +
                                             ImGui::GetFrameHeightWithSpacing())));
    ImGui::PushID(&t); // each thread's ids are its own: a card opened here is not opened in another thread's row of the same number
    // selecting text in the transcript leaves the input, so the copy chord is not taken by the field (a plain click keeps it)
    if (ImGui::IsWindowHovered() && (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4) || ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) && ImGui::GetIO().WantTextInput) {
        ImGui::ClearActiveID();
    }
    find.itemY.assign(t.items.size(), -1);
    if (t.loadingHistory()) {
        // a remote thread's transcript is on its way: say so at once, in the place the first rows will take
        const ImVec2 at = ImGui::GetCursorScreenPos();
        imshell::SpinnerOverlay(ImGui::GetWindowDrawList(), ImVec2(at.x + left + 7, at.y + ImGui::GetTextLineHeight() * 0.5f + 5), 7, 2,
                                ImGui::GetColorU32(colors.overlay1));
        ImGui::SetCursorPos(ImVec2(left + 24, ImGui::GetCursorPosY() + 2));
        ImGui::TextColored(colors.overlay1, t.loadingMs() > 15000 ? "Still waiting for %s..." : "Loading conversation from %s...", t.host.c_str());
        imshell::requestFrames(std::chrono::milliseconds(100));
    }
    // the hit being shown: a bar at its left
    const auto mark = [&](size_t i) {
        if (find.open && find.at < static_cast<int>(find.hits.size()) && find.hits[find.at] == i) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x - 12, at.y),
                                                      ImVec2(at.x - 9, at.y + ImGui::GetTextLineHeight() * 1.5f),
                                                      ImGui::GetColorU32(colors.yellow), 2);
        }
    };
    // a divider being dragged: the text keeps the width it had and reflows once when it is let go, so a
    // frame is not a relayout of every row and the text does not trail the scroll (the right side crops)
    static bool dividerDown = false;
    static float frozenWidth = 0;
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const ImGuiWindow* over = ImGui::GetCurrentContext()->HoveredWindow;
        const std::string name = over ? over->Name : "";
        dividerDown = name.find("handle") != std::string::npos || name.find("divider") != std::string::npos;
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        dividerDown = false;
    }
    if (!dividerDown) {
        frozenWidth = 0;
    } else if (frozenWidth <= 0) {
        frozenWidth = width;
    }
    const float rowWidth = dividerDown ? frozenWidth : width;
    if (dividerDown) {
        imshell::requestFrames(); // the end of the drag is drawn
    }
    ImGui::Indent(left);
    ImGui::PushTextWrapPos(left + rowWidth);
    // only the rows near the view are drawn; the others are a gap of their last measured height
    // (an estimate until drawn once). a row is an item or a fold of tool calls, keyed by its first item
    struct RowHeights {
        std::vector<float> h; // 0 = not measured yet
        float width = 0;
    };
    static std::map<const Thread*, RowHeights> rowHeights;
    RowHeights& rows = rowHeights[&t];
    // a new width keeps the old heights as estimates: clearing them made every row a guess each frame of a drag
    if (std::fabs(rows.width - rowWidth) > 0.5f) {
        imshell::requestFrames(std::chrono::milliseconds(300)); // the reflow's catch-up frames (heights, scroll anchor) must be drawn, not left until the next event
    }
    rows.width = rowWidth;
    rows.h.resize(t.items.size(), 0.0f);
    float guess = 120.0f;
    {
        float sum = 0;
        size_t known = 0;
        for (const float v : rows.h) {
            if (v > 0) {
                sum += v;
                ++known;
            }
        }
        if (known) {
            guess = sum / static_cast<float>(known);
        }
    }
    const bool virtualize = !find.open; // the find bar jumps to rows that must exist
    constexpr float overdraw = 800;
    const float viewTop = ImGui::GetScrollY(), gapSpacing = ImGui::GetStyle().ItemSpacing.y;
    // one line a second while the view moves: how the scroll position steps from frame to frame
    // (uneven steps, stops in the middle of a motion, back-and-forth) and how often the anchoring fires
    static struct ScrollTally {
        float last = 0, d1 = 0, d2 = 0, biggest = 0, moved = 0, shifted = 0;
        int frames = 0, stops = 0, reversals = 0, shifts = 0;
        double windowFrom = trace::nowMs();
        void frame(float y) {
            const float d = y - last;
            last = y;
            if (d != 0) {
                frames++, moved += std::fabs(d), biggest = std::max(biggest, std::fabs(d));
                stops += d2 != 0 && d1 == 0;     // moving, one frame still, moving again
                reversals += d1 != 0 && (d1 < 0) != (d < 0);
            }
            d2 = d1, d1 = d;
            if (const double now = trace::nowMs(); now - windowFrom >= 1000) {
                if (frames > 0) {
                    trace::line(std::format("scroll  moved-frames={} distance={:.0f} biggest-step={:.1f} stops={} reversals={} anchor-shifts={} shifted={:.0f}",
                                            frames, moved, biggest, stops, reversals, shifts, shifted));
                }
                *this = ScrollTally{.last = y, .windowFrom = now};
            }
        }
        void shift(float s) {
            shifts += s != 0, shifted += std::fabs(s);
        }
    } scrollTally;
    scrollTally.frame(viewTop);
    const float drawFrom = viewTop - overdraw, drawTo = viewTop + ImGui::GetWindowHeight() + overdraw;
    float shiftAbove = 0; // rows wholly above the view changed height: the view moves by it to stay on its text
    // not at the end: rows above that changed height move the rows after them in this frame too (the scroll
    // catches up next frame), so the text under the eye stays still while the width changes
    const bool anchoring = !find.open && !find.jump && !t.replaying() && shownRevision >= 0 &&
                           ImGui::GetScrollY() < ImGui::GetScrollMaxY() - 2;
    // by index: answering a sign-in can add an item and move the rest
    for (size_t i = 0; i < t.items.size(); ++i) {
        // finished tool calls in a row, with nothing to look at (no edits), fold into one line
        size_t end = i;
        while (end < t.items.size() && foldable(t.items[end])) {
            ++end;
        }
        const size_t rowEnd = end - i >= 3 ? end : i + 1;
        const float y0 = ImGui::GetCursorPosY();
        const float was = rows.h[i] > 0 ? rows.h[i] : guess;
        if (virtualize && (y0 + was < drawFrom || y0 > drawTo)) {
            for (size_t k = i; k < rowEnd; ++k) {
                find.itemY[k] = y0;
            }
            ImGui::Dummy(ImVec2(0, std::max(1.0f, was - gapSpacing)));
            i = rowEnd - 1;
            continue;
        }
        const auto measured = [&] {
            const float h = ImGui::GetCursorPosY() - y0;
            if (y0 + was <= viewTop) {
                shiftAbove += h - was;
                if (anchoring) {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - (h - was));
                }
            }
            rows.h[i] = h;
        };
        if (end - i >= 3) {
            auto& open = openGroups[&t];
            const bool shown = open.contains(i);
            if (toolGroupRow(t, i, end, rowWidth, shown)) {
                if (shown) {
                    open.erase(i);
                } else {
                    open.insert(i);
                }
            }
            for (size_t k = i; k < end; ++k) {
                find.itemY[k] = ImGui::GetCursorPosY(); // folded: the line stands for them
                if (shown) {
                    mark(k);
                    transcriptItem(t, t.items[k], static_cast<int>(k), rowWidth);
                }
            }
            measured();
            i = end - 1;
            continue;
        }
        find.itemY[i] = ImGui::GetCursorPosY();
        mark(i);
        transcriptItem(t, t.items[i], static_cast<int>(i), rowWidth);
        measured();
    }
    // how long the turn has run
    std::string working = "Working";
    if (t.busy() && !t.starting()) {
        const auto since = turnSince.try_emplace(&t, std::chrono::steady_clock::now()).first->second;
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - since).count();
        working += secs < 60 ? std::format("  ·  {}s", secs) : std::format("  ·  {}m {:02}s", secs / 60, secs % 60);
    } else {
        turnSince.erase(&t);
    }
    const std::string startText = startLabel(t); // asked every frame: it forgets the clock when the start is over
    if (t.busy()) { // a start the user did not ask for (the agent warming up) shows nothing
        ui::Progress(-1, t.starting() ? startText.c_str() : working.c_str(), 200);
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M)); // clear of the child's bottom edge
    }
    scrollTally.shift(shiftAbove);
    ImGui::PopTextWrapPos();
    ImGui::Unindent(left);
    // the composer covers the bottom `grown` of this child: a spacer of that height below the content lets the last line scroll
    // up above it, and sits below the text so growing the composer moves nothing
    static std::map<const Thread*, std::pair<float, float>> spacer; // per thread: the spacer and the content end of the frame before
    const float contentEnd = ImGui::GetCursorPosY();
    if (grown > 0) {
        ImGui::Dummy(ImVec2(0, grown));
    }
    const auto [lastGrown, lastEnd] = spacer[&t]; // scroll max still holds last frame's spacer
    spacer[&t] = {grown, contentEnd};
    // a scroll up while history is still arriving stops the pull to the end. over a code block (a
    // child window) or with the composer focused a plain hover test fails, and the view would be
    // pulled back every frame; a view clearly above where the pull put it counts too (scrollbar, keys)
    static std::set<const Thread*> scrolledAway;
    static std::map<const Thread*, float> pulledTo;
    constexpr auto overView = ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem;
    const auto pulled = pulledTo.find(&t);
    const bool moved = t.replaying() && pulled != pulledTo.end() && ImGui::GetScrollY() < pulled->second - 24;
    if ((ImGui::IsWindowHovered(overView) && ImGui::GetIO().MouseWheel > 0) || moved) {
        scrolledAway.insert(&t);
        shownRevision = std::max(shownRevision, 0);
    }
    if (!t.replaying()) {
        scrolledAway.erase(&t);
        pulledTo.erase(&t);
    }
    if (shownRevision < 0 || (t.replaying() && !scrolledAway.contains(&t))) {
        ImGui::SetScrollHereY(1.0f);
        // a few frames: what was just added is laid out by then; history still arriving restarts it
        shownRevision = t.replaying() ? -3 : shownRevision + 1;
        pulledTo[&t] = ImGui::GetScrollMaxY();
    } else if (find.jump && find.at < static_cast<int>(find.hits.size()) && find.itemY[find.hits[find.at]] >= 0) {
        ImGui::SetScrollY(std::max(0.0f, find.itemY[find.hits[find.at]] - 60));
        find.jump = false;
    } else if (!find.open && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - lastGrown - 2) {
        if (contentEnd != lastEnd) { // at the end of the text: a reply that grows stays in view (a taller composer alone moves nothing)
            ImGui::SetScrollHereY(1.0f);
        }
    } else if (shiftAbove != 0) {
        ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() + shiftAbove)); // keep the text in view where it was
    }
    if (!restoredNow) { // the place to come back to
        ViewState& view = views[&t];
        view.scrollY = ImGui::GetScrollY();
        view.atBottom = shownRevision < 0 || ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - lastGrown - 2;
    }
    const bool away = ImGui::GetScrollY() < ImGui::GetScrollMaxY() - 80;
    const ImVec2 viewAt = ImGui::GetWindowPos(), viewSize = ImGui::GetWindowSize();
    if (ImGui::GetScrollMaxX() > 0) {
        ImGui::SetScrollX(0); // never sideways: anything wider scrolls inside itself
    }
    ImGui::PopID();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (away && shownRevision >= 0) {
        // further up while there is more below: a way back to the newest. a small child of
        // its own over the transcript, so the text under it does not take the click
        const ImVec2 back = ImGui::GetCursorScreenPos();
        const float size = 30;
        ImGui::SetCursorScreenPos(ImVec2(viewAt.x + left + (width - size) * 0.5f, viewAt.y + viewSize.y - grown - size - 10));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("to-newest", ImVec2(size, size), 0, ImGuiWindowFlags_NoScrollbar);
        ImGui::PushStyleColor(ImGuiCol_Button, colors.surface1);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, size * 0.5f);
        if (ImGui::Button(icon::arrow_down(), ImVec2(size, size))) {
            shownRevision = -3;
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            tip("To the newest");
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::SetCursorScreenPos(back); // what follows goes where it would without the button
    }
    // what waits for the running turn, each removable
    int drop = -1, now = -1;
    for (size_t i = 0; i < t.queue.size(); ++i) {
        ImGui::SetCursorPosX(left + 8);
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0)); // a quiet x, lit on hover
        ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
        if (ImGui::SmallButton(icon::xmark())) {
            drop = static_cast<int>(i);
        }
        if (ImGui::IsItemHovered()) {
            tip("Remove from the queue");
        }
        ImGui::SameLine(0, 2);
        if (ImGui::SmallButton(icon::arrow_up())) {
            now = static_cast<int>(i);
        }
        if (ImGui::IsItemHovered()) {
            tip("Send now: stops the running turn");
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::PopID();
        ImGui::SameLine();
        ImGui::TextColored(colors.overlay1, "Queued: %s",
                           cut(t.queue[i].text.substr(0, t.queue[i].text.find('\n')), 90).c_str());
    }
    if (drop >= 0) {
        t.dropQueued(static_cast<size_t>(drop));
    } else if (now >= 0) {
        t.sendNow(static_cast<size_t>(now));
    }
    attachedRows(left);
    ImGui::SetCursorPos(ImVec2(left, ImGui::GetCursorPosY() - grown));
    composer(t, width);
    statusLine(t, left);
}

void App::recordPick(const std::string& key, const std::string& file) {
    auto& picks = data.picks[key];
    const long long now = std::time(nullptr);
    const auto at = std::ranges::find_if(picks, [&](const auto& p) { return std::get<0>(p) == file; });
    if (at != picks.end()) {
        ++std::get<1>(*at);
        std::get<2>(*at) = now;
    } else {
        picks.emplace_back(file, 1, now);
    }
    constexpr size_t kept = 50;
    if (picks.size() > kept) { // the longest unused go
        std::ranges::sort(picks, [](const auto& a, const auto& b) { return std::get<2>(a) > std::get<2>(b); });
        picks.resize(kept);
    }
    Store::saveSettings(dataDir_, data);
}

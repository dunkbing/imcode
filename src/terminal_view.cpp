#include "app.hpp"

#include "imgui_internal.h"
#include "imshell/frames.hpp"
#include "colors.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>
#include <cstdlib>

using Theme = imshell::Theme;

namespace {
    // what is typed goes to the shell: text as it is, the rest through the key encoder
    void sendKeys(Terminal& term) {
        const ImGuiIO& io = ImGui::GetIO();
        // imgui swaps cmd and ctrl on macos: there KeyCtrl is cmd and KeySuper is ctrl
        const bool ctrl = io.ConfigMacOSXBehaviors ? io.KeySuper : io.KeyCtrl;
        const bool cmd = io.ConfigMacOSXBehaviors ? io.KeyCtrl : io.KeySuper;
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false)) {
            if (const char* text = ImGui::GetClipboardText(); text && *text) {
                term.paste(text);
            }
            return;
        }
        // shortcut: text skips the encoder, so programs that ask for every key as an escape
        // code (kitty keyboard, report-all) get plain letters; send key events with utf8 then
        for (int i = 0; !ctrl && !cmd && i < io.InputQueueCharacters.Size; ++i) {
            char utf8[5];
            ImTextCharToUtf8(utf8, io.InputQueueCharacters[i]);
            term.scroll(0);
            term.write(utf8);
        }
        const GhosttyMods mods = (io.KeyShift ? GHOSTTY_MODS_SHIFT : 0) | (ctrl ? GHOSTTY_MODS_CTRL : 0) |
                                 (io.KeyAlt ? GHOSTTY_MODS_ALT : 0);
        static const std::pair<ImGuiKey, GhosttyKey> special[] = {
            {ImGuiKey_Enter, GHOSTTY_KEY_ENTER},
            {ImGuiKey_KeypadEnter, GHOSTTY_KEY_NUMPAD_ENTER},
            {ImGuiKey_Backspace, GHOSTTY_KEY_BACKSPACE},
            {ImGuiKey_Tab, GHOSTTY_KEY_TAB},
            {ImGuiKey_Escape, GHOSTTY_KEY_ESCAPE},
            {ImGuiKey_UpArrow, GHOSTTY_KEY_ARROW_UP},
            {ImGuiKey_DownArrow, GHOSTTY_KEY_ARROW_DOWN},
            {ImGuiKey_LeftArrow, GHOSTTY_KEY_ARROW_LEFT},
            {ImGuiKey_RightArrow, GHOSTTY_KEY_ARROW_RIGHT},
            {ImGuiKey_Home, GHOSTTY_KEY_HOME},
            {ImGuiKey_End, GHOSTTY_KEY_END},
            {ImGuiKey_PageUp, GHOSTTY_KEY_PAGE_UP},
            {ImGuiKey_PageDown, GHOSTTY_KEY_PAGE_DOWN},
            {ImGuiKey_Insert, GHOSTTY_KEY_INSERT},
            {ImGuiKey_Delete, GHOSTTY_KEY_DELETE},
        };
        for (const auto& [from, to] : special) {
            if (ImGui::IsKeyPressed(from, true)) {
                term.key(to, mods);
            }
        }
        for (int i = 0; i < 12; ++i) {
            if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_F1 + i), true)) {
                term.key(static_cast<GhosttyKey>(GHOSTTY_KEY_F1 + i), mods);
            }
        }
        // ctrl+letter arrives as a key, not as text
        // shortcut: letters only; ctrl with [ \ ] / space is not sent, add them to the table
        for (int i = 0; ctrl && !cmd && i < 26; ++i) {
            if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(ImGuiKey_A + i), true)) {
                term.key(static_cast<GhosttyKey>(GHOSTTY_KEY_A + i), mods, static_cast<uint32_t>('a' + i));
            }
        }
    }
    // a drag selects cells in reading order; positions are on the screen as shown
    struct Selection {
        int ax = 0, ay = 0, bx = 0, by = 0;
        bool down = false, active = false;
        [[nodiscard]] bool covers(int x, int y) const {
            if (!active) {
                return false;
            }
            const bool swap = by < ay || (by == ay && bx < ax);
            const int x0 = swap ? bx : ax, y0 = swap ? by : ay, x1 = swap ? ax : bx, y1 = swap ? ay : by;
            return (y > y0 || (y == y0 && x >= x0)) && (y < y1 || (y == y1 && x <= x1));
        }
    };
    Selection selection;
} // namespace

void App::toggleTerminal() {
    terminalOpen = !terminalOpen;
    focusTerminal = terminalOpen;
    focusInput = !terminalOpen;
}

// the thread's terminal, filling what is left of the window below the chat
void App::terminalPanel(Thread& t) {
    const Colors colors = themeColors();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.crust);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 6));
    // no nav: tab and the arrows are the shell's
    ImGui::BeginChild("terminal", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse);
    if (std::exchange(focusTerminal, false)) {
        // the composer is in the same window tree: focusing this child alone would leave
        // its text field active, and typing would go there
        ImGui::ClearActiveID();
        ImGui::SetWindowFocus();
    }
    const bool focused = ImGui::IsWindowFocused();
    const ImVec2 cell(ImGui::CalcTextSize("M").x, ImGui::GetTextLineHeight());
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const int cols = std::max(2, static_cast<int>(avail.x / cell.x));
    const int rows = std::max(1, static_cast<int>(avail.y / cell.y));

    auto& term = terminals[&t];
    const bool restart = term && term->failed() && focused && ImGui::IsKeyPressed(ImGuiKey_Enter, false);
    if (restart) {
        trace::event("terminal.close", std::format("thread={} reason=restart", t.title.substr(0, 30)));
        term.reset();
    }
    if (!term) {
        trace::event("terminal.spawn", std::format("thread={} host={} reason={}", t.title.substr(0, 30), t.host.empty() ? "local" : t.host,
                                                    restart ? "restart" : t.signInWatch ? "sign-in" : "panel-open"));
        term = std::make_unique<Terminal>(
            [host = t.host, cwd = t.cwd](int c, int r, std::string& error) -> std::unique_ptr<Pty> {
                if (host.empty()) {
                    return Terminal::local(cwd, {}, c, r, error);
                }
                Ssh::Error failed;
                const auto session = Ssh::session(host, "", failed);
                error = failed.message;
                return session ? session->shell(c, r, cwd, error) : nullptr;
            },
            cols, rows, [] { imshell::requestFrames(); });
    }
    term->resize(cols, rows);
    term->poll();
    // the user left the shell (exit, ctrl+d): the panel goes with it. one that never started
    // stays, with its reason
    terminalExited = term->ended() && !term->failed();
    // once the shell has printed its prompt: typed earlier, the line shows twice
    if (!terminalRun.empty() && !term->ended() &&
        !(term->rowText(0) + term->rowText(1) + term->rowText(2)).empty()) {
        term->write(std::exchange(terminalRun, {}) + "\r");
    }
    // a sign-in typed there ends with a marker line: 0 goes on to the session, anything else is said on the card
    if (t.signInWatch && terminalRun.empty() && !term->ended()) {
        for (int y = 0; y < rows; ++y) {
            const std::string line = term->rowText(y);
            const size_t at = line.find("imcode-signin-exit:");
            if (at == std::string::npos || at + 19 >= line.size() || !std::isdigit(static_cast<unsigned char>(line[at + 19]))) {
                continue; // the typed command shows `%s` after the colon, the output a number
            }
            t.signInWatch = false;
            t.signInExit = std::atoi(line.c_str() + at + 19);
            if (t.signInExit == 0) {
                for (auto& item : t.items) {
                    if (item.kind == Item::Kind::Auth && item.terminalSignIn) {
                        t.continueAfterTerminalSignIn(item);
                        break;
                    }
                }
            }
            break;
        }
    }
    const ImGuiIO& io = ImGui::GetIO();
    // cmd+c on macos (imgui calls it ctrl there), ctrl+shift+c elsewhere: ctrl+c is the shell's
    const bool copyChord = selection.active && focused && io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false) &&
                           (io.ConfigMacOSXBehaviors || io.KeyShift);
    if (focused && !restart && !term->ended() && !copyChord) { // that enter is not the new shell's
        if (io.InputQueueCharacters.Size > 0) {
            selection.active = false;
        }
        sendKeys(*term);
    }
    const ImVec2 cursorAt = io.MousePos;
    const int mx = std::clamp(static_cast<int>(std::floor((cursorAt.x - origin.x) / cell.x)), 0, cols - 1);
    const int my = std::clamp(static_cast<int>(std::floor((cursorAt.y - origin.y) / cell.y)), 0, rows - 1);
    bool released = false;
    if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(0)) {
        selection = {mx, my, mx, my, true, false};
    } else if (selection.down) {
        selection.down = ImGui::IsMouseDown(0);
        released = !selection.down;
        if (selection.down) {
            selection.bx = mx;
            selection.by = my;
            selection.active = selection.active || mx != selection.ax || my != selection.ay;
        }
    }
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0 && ImGui::IsWindowHovered()) {
        selection.active = false;
        // a notch is three rows; small trackpad steps still move one
        term->scroll(-static_cast<int>(wheel * 3 + (wheel > 0 ? 0.999f : -0.999f)));
    }

    ghostty_render_state_update(term->render, term->vt);
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    ghostty_render_state_get(term->render, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
    const bool cursorShown = cursor.visible && cursor.viewport_has_value && !term->ended();
    ghostty_render_state_get(term->render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &term->rows);
    std::vector<std::vector<std::string>> grid(rows); // what each cell shows, for copying
    std::vector<char> wrapped(rows, 0);
    const ImU32 textColor = ImGui::GetColorU32(colors.text);
    const ImU32 backColor = ImGui::GetColorU32(colors.crust);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    // backgrounds under all text: a wide character reaches into the next cell
    draw->ChannelsSplit(2);
    for (int y = 0; y < rows && ghostty_render_state_row_iterator_next(term->rows); ++y) {
        ghostty_render_state_row_get(term->rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &term->cells);
        GhosttyRow raw = 0;
        bool wraps = false;
        if (ghostty_render_state_row_get(term->rows, GHOSTTY_RENDER_STATE_ROW_DATA_RAW, &raw) == GHOSTTY_SUCCESS) {
            ghostty_row_get(raw, GHOSTTY_ROW_DATA_WRAP, &wraps);
        }
        wrapped[y] = wraps;
        for (int x = 0; x < cols && ghostty_render_state_row_cells_next(term->cells); ++x) {
            const ImVec2 at(origin.x + static_cast<float>(x) * cell.x,
                            origin.y + static_cast<float>(y) * cell.y);
            GhosttyStyle style{};
            ghostty_render_state_row_cells_get(term->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE,
                                               &style);
            // 16, 256 and rgb colours arrive resolved; no value = the theme's
            GhosttyColorRgb rgb{};
            ImU32 fg = textColor, bg = backColor;
            if (ghostty_render_state_row_cells_get(
                    term->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, &rgb) == GHOSTTY_SUCCESS) {
                fg = IM_COL32(rgb.r, rgb.g, rgb.b, 255);
            }
            bool fill = ghostty_render_state_row_cells_get(
                            term->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR, &rgb) ==
                        GHOSTTY_SUCCESS;
            if (fill) {
                bg = IM_COL32(rgb.r, rgb.g, rgb.b, 255);
            }
            if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) {
                std::swap(fg, bg);
                fill = true;
            }
            if (focused && cursorShown && x == cursor.viewport_x && y == cursor.viewport_y) {
                fg = backColor; // the block cursor
                bg = textColor;
                fill = true;
            }
            if (style.flags & GHOSTTY_STYLE_FLAG_FAINT) {
                fg = (fg & ~IM_COL32_A_MASK) | (0x80u << IM_COL32_A_SHIFT);
            }
            const ImVec2 end(at.x + cell.x, at.y + cell.y);
            if (fill) {
                draw->ChannelsSetCurrent(0);
                draw->AddRectFilled(at, end, bg);
            }
            if (selection.covers(x, y)) {
                draw->ChannelsSetCurrent(0);
                draw->AddRectFilled(at, end, ImGui::GetColorU32(ImGuiCol_TextSelectedBg));
            }
            draw->ChannelsSetCurrent(1);
            uint8_t text[64];
            GhosttyBuffer buf{.ptr = text, .cap = sizeof(text), .len = 0};
            const bool has = ghostty_render_state_row_cells_get(
                                 term->cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_UTF8, &buf) ==
                                 GHOSTTY_SUCCESS &&
                             buf.len > 0;
            grid[y].push_back(has ? std::string(reinterpret_cast<const char*>(text), buf.len) : " ");
            if (has && !(style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE)) {
                const char* begin = reinterpret_cast<const char*>(text);
                draw->AddText(at, fg, begin, begin + buf.len);
                // shortcut: one font face; bold is drawn twice, italic stays upright
                if (style.flags & GHOSTTY_STYLE_FLAG_BOLD) {
                    draw->AddText(ImVec2(at.x + 0.6f, at.y), fg, begin, begin + buf.len);
                }
            }
            if (GHOSTTY_STYLE_UNDERLINE(style)) {
                draw->AddLine(ImVec2(at.x, end.y - 1), ImVec2(end.x, end.y - 1), fg);
            }
        }
    }
    draw->ChannelsMerge();
    // cmd-click (ctrl-click elsewhere) on a link opens it; one on the host's localhost is forwarded
    if (released && !selection.active && io.KeyCtrl) {
        size_t from = static_cast<size_t>(my), to = from;
        while (from > 0 && wrapped[from - 1]) {
            --from;
        }
        while (to + 1 < static_cast<size_t>(rows) && wrapped[to]) {
            ++to;
        }
        std::string line;
        size_t at = 0;
        for (size_t y = from; y <= to; ++y) {
            for (size_t x = 0; x < grid[y].size(); ++x) {
                if (y == static_cast<size_t>(my) && x == static_cast<size_t>(mx)) {
                    at = line.size();
                }
                line += grid[y][x];
            }
        }
        const size_t start = line.find_last_of(" ", at) == std::string::npos ? 0 : line.find_last_of(" ", at) + 1;
        std::string word = line.substr(start, line.find(' ', at) == std::string::npos ? std::string::npos : line.find(' ', at) - start);
        if (const size_t http = word.find("http"); http != std::string::npos && word.find("://", http) != std::string::npos) {
            word = word.substr(http);
            while (!word.empty() && std::string(".,;:)>]'\"").find(word.back()) != std::string::npos) {
                word.pop_back();
            }
            openLink(t.host, word);
        }
    }
    if (copyChord) {
        // a row that wraps continues on the next: no line break there, so a long link stays one
        const bool swap = selection.by < selection.ay || (selection.by == selection.ay && selection.bx < selection.ax);
        const int x0 = swap ? selection.bx : selection.ax, y0 = swap ? selection.by : selection.ay;
        const int x1 = swap ? selection.ax : selection.bx, y1 = swap ? selection.ay : selection.by;
        std::string copied;
        for (int y = y0; y <= y1 && y < rows; ++y) {
            std::string line;
            const int to = std::min(y == y1 ? x1 : cols - 1, static_cast<int>(grid[y].size()) - 1);
            for (int x = y == y0 ? x0 : 0; x <= to; ++x) {
                line += grid[y][x];
            }
            if (!wrapped[y] || y == y1) {
                line.erase(line.find_last_not_of(' ') + 1);
            }
            copied += line;
            copied += wrapped[y] || y == y1 ? "" : "\n";
        }
        ImGui::SetClipboardText(copied.c_str());
    }
    if (!focused && cursorShown) {
        const ImVec2 at(origin.x + static_cast<float>(cursor.viewport_x) * cell.x,
                        origin.y + static_cast<float>(cursor.viewport_y) * cell.y);
        draw->AddRect(at, ImVec2(at.x + cell.x, at.y + cell.y), textColor);
    }
    if (term->ended()) {
        const char* hint = "Click here and press Enter to try again.";
        draw->AddText(ImVec2(origin.x, origin.y + avail.y - cell.y), ImGui::GetColorU32(colors.overlay1),
                      hint);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void App::closeTerminal(const Thread* t, const char* reason) {
    if (terminals.erase(t) > 0) {
        trace::event("terminal.close", std::format("thread={} reason={}", t->title.substr(0, 30), reason));
    }
    terminalShown.erase(t);
}

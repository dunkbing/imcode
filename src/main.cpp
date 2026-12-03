#include "tip.hpp"
#include "platform.hpp"
#include "app.hpp"
#include "core_server.hpp"
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
#include "core_dock.hpp"
#endif
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32) // glfw shells; linux is gtk
#include <GLFW/glfw3.h>
#endif
#include "text.hpp"
#include "trace.hpp"

#include "code_colors.hpp"
#include "imshell/text_input.hpp"
#include "imshell/markdown.hpp"
#include "notify.hpp"
#include "imgui_internal.h"
#include "imshell/alert.hpp"
#include "imshell/button.hpp"
#include "imshell/components.hpp"
#include "imshell/embedded.hpp"
#include "imshell/fonts.hpp"
#include "imshell/image.hpp"
#include "imshell/resizable.hpp"
#include "imshell/frames.hpp"
#include "colors.hpp"
#include "imshell/title_bar.hpp"
#include "imshell/tray.hpp"
#if defined(__APPLE__) && !TARGET_OS_IPHONE
#include <CoreGraphics/CoreGraphics.h>
#endif
#include "imshell/notifications.hpp"
#include "imshell/updater.hpp"
#include <algorithm>
#include <thread>
#include <tuple>
#include <utility>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#ifdef _WIN32
#define timegm _mkgmtime // the same, under msvc's name
#endif
#include <format>
#include <fstream>
#include <iomanip>
#include <sstream>

using Theme = imshell::Theme;
namespace ui = imshell::ui;


#if defined(__APPLE__) || defined(__linux__)
#include <sys/utsname.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

// what this run is on, for the head of the trace log: names and numbers only, no secrets
static void traceEnvironment(const std::filesystem::path& dataDir) {
    trace::env(std::format("app=ImCode version={} commit={} dirty={} build={} built={}_{} imshell={} imgui={}", IMCODE_VERSION, IMCODE_COMMIT,
                           IMCODE_DIRTY, IMCODE_BUILD_TYPE, __DATE__, __TIME__, IMCODE_IMSHELL_COMMIT, IMGUI_VERSION));
    std::string os = "unknown", arch = "unknown", model, host, user;
#if defined(__APPLE__) || defined(__linux__)
    utsname name{};
    if (uname(&name) == 0) {
        os = std::format("{} {}", name.sysname, name.release);
        arch = name.machine;
    }
    char hostName[256] = {};
    if (gethostname(hostName, sizeof hostName - 1) == 0) {
        host = hostName;
    }
#endif
#ifdef __APPLE__
    char text[128] = {};
    size_t size = sizeof text;
    if (sysctlbyname("kern.osproductversion", text, &size, nullptr, 0) == 0) {
        os = std::format("macOS {} ({})", text, os);
    }
    size = sizeof text;
    if (sysctlbyname("hw.model", text, &size, nullptr, 0) == 0) {
        model = text;
    }
#endif
    if (const char* name = std::getenv("USER")) {
        user = name;
    }
    trace::env(std::format("os={} arch={} model={} host={} user={}", os, arch, model.empty() ? "-" : model, host.empty() ? "-" : host,
                           user.empty() ? "-" : user));
    trace::env(std::format("data={}", dataDir.string()));
}
constexpr float barHeight = 40; // taller than the os default: air above and below its row

int runHeadless(App& app, const char* out, int width, int height, int frames); // headless.cpp

bool rowButton(const char* id, bool chosen, float height, ImGuiSelectableFlags flags, float rounding, float rightInset) {
    const Colors colors = themeColors();
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x - rightInset;
    // the selectable only takes the click: its own square highlight is not drawn
    for (const ImGuiCol col : {ImGuiCol_Header, ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive}) {
        ImGui::PushStyleColor(col, ImVec4(0, 0, 0, 0));
    }
    const bool clicked = ImGui::Selectable(id, false, flags, ImVec2(width, height));
    ImGui::PopStyleColor(3);
    if (chosen || ImGui::IsItemHovered()) {
        ImVec4 fill = colors.surface0;
        fill.w = chosen ? 1.0f : 0.5f;
        ImGui::GetWindowDrawList()->AddRectFilled(min, ImVec2(min.x + width, min.y + height),
                                                  ImGui::GetColorU32(fill), rounding);
    }
    return clicked;
}

// the mark drawn at min, no layout; width size + 4
void drawProjectBadge(ImDrawList* draw, ImVec2 min, const std::string& name, float size) {
    const Colors colors = themeColors();
    const ImVec4 tints[] = {colors.blue, colors.peach, colors.green, colors.purple, colors.teal, colors.rose};
    size_t hash = 0;
    for (const char c : name) {
        hash = hash * 31 + static_cast<unsigned char>(c);
    }
    const ImVec4 tint = tints[hash % std::size(tints)];
    // the first two letters or digits, upper case
    std::string letters;
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) && letters.size() < 2) {
            letters += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    draw->AddRectFilled(min, ImVec2(min.x + size + 4, min.y + size),
                        ImGui::GetColorU32(ImVec4(tint.x, tint.y, tint.z, 0.22f)), 4);
    ImGui::PushFont(nullptr, size * 0.62f);
    const ImVec2 text = ImGui::CalcTextSize(letters.c_str());
    draw->AddText(ImVec2(min.x + (size + 4 - text.x) * 0.5f, min.y + (size - text.y) * 0.5f),
                  ImGui::GetColorU32(tint), letters.c_str());
    ImGui::PopFont();
}

void projectBadge(const std::string& name, float size) {
    const float line = ImGui::GetTextLineHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size + 4, line));
    drawProjectBadge(ImGui::GetWindowDrawList(), ImVec2(at.x, std::floor(at.y + (line - size) * 0.5f)), name, size);
}

std::tm localTm(time_t when) {
    std::tm out{};
#ifdef _WIN32
    localtime_s(&out, &when);
#else
    localtime_r(&when, &out);
#endif
    return out;
}

std::string ago(long long unixSeconds) {
    const long long s = std::max(0LL, static_cast<long long>(std::time(nullptr)) - unixSeconds);
    return unixSeconds == 0 ? ""
           : s < 60         ? "now"
           : s < 3600       ? std::format("{}m", s / 60)
           : s < 86400      ? std::format("{}h", s / 3600)
                            : std::format("{}d", s / 86400);
}

// the modifiers the os says are down against the ones imgui holds: a key-up that never reached the window (a native
// menu, the input method, a screenshot overlay) leaves imgui with a stuck Shift, which makes Left extend a selection
// and Enter a new line. the os is the truth: imgui is told, and the disagreement is logged
static void syncModifiers() {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    ImGuiIO& io = ImGui::GetIO();
    const CGEventFlags os = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
    const struct {
        ImGuiKey key;
        CGEventFlags flag;
        bool imgui;
        const char* name;
    } mods[] = {{ImGuiMod_Shift, kCGEventFlagMaskShift, io.KeyShift, "shift"},
                {ImGuiMod_Ctrl, kCGEventFlagMaskControl, io.KeyCtrl, "ctrl"},
                {ImGuiMod_Alt, kCGEventFlagMaskAlternate, io.KeyAlt, "alt"},
                {ImGuiMod_Super, kCGEventFlagMaskCommand, io.KeySuper, "cmd"}};
    static unsigned logged = 0; // the mismatches already reported: one line per change, not per frame
    unsigned now = 0;
    for (int i = 0; i < 4; ++i) {
        const bool down = (os & mods[i].flag) != 0;
        if (mods[i].imgui == down) {
            continue;
        }
        now |= 1u << i;
        if (!(logged & (1u << i))) {
            trace::event("modifier.mismatch", std::format("{} imgui={} os={} frame={}", mods[i].name, mods[i].imgui, down, ImGui::GetFrameCount()));
        }
        io.AddKeyEvent(mods[i].key, down);
    }
    logged = now;
#endif
}

// a tray icon must be showing, else a hidden window could not be brought back
bool App::closeRequested() {
    if (!data.keepRunning || imshell::QuitRequested() || !imshell::tray::Available()) {
        return true;
    }
    imshell::HideWindow();
    return false;
}


// the window is closing for good: a core that is not kept goes with it
// a core on a machine is not this window's: it keeps the sessions there running (Close Background stops it)
void App::endCoreIfNotKept() {
    if (client && client->ready() && !data.keepWorking) {
        client->request("server.stop", {{"ifIdle", true}});
    }
}

// every core this window is attached to saves and exits
void App::stopCores() {
    for (auto& remote : remotes) {
        if (remote->ready()) {
            remote->client().request("server.stop", {});
        }
    }
    if (client && client->ready()) {
        client->request("server.stop", {});
    }
}

// Close Background: the cores save and exit, and so does this window. caller holds hostMutex
void App::closeBackground() {
    const auto stop = [this] {
        stopCores();
        imshell::Quit();
    };
    const auto working = std::ranges::count_if(data.threads, [](const auto& t) { return t->busy(); });
    if (working == 0) {
        stop();
        return;
    }
    imshell::Alert::show("Close Background?", std::format("{} thread{} still working. Closing stops {}.", working, working == 1 ? " is" : "s are", working == 1 ? "it" : "them"),
                         {{"Close Background", stop, imshell::AlertButton::Style::Destructive},
                          {"Cancel", nullptr, imshell::AlertButton::Style::Cancel}});
}

void App::applyTray() {
    if (TARGET_OS_IPHONE) {
        return;
    }
    if (!data.keepRunning) {
        imshell::tray::Remove();
        return;
    }
    // macos draws a template from the alpha; windows wants the colour icon
    const EmbeddedImage* icon = findEmbeddedImage(
#ifdef __APPLE__
        "tray"
#else
        "imcode-256"
#endif
    );
    std::vector<imshell::tray::Item> items{{.label = "Show ImCode", .onClick = [] { imshell::ShowWindow(); }},
                                           {.separator = true},
                                           {.label = "Quit ImCode", .onClick = [] { imshell::Quit(); }}};
    if (client) { // quitting leaves the threads running in the core; this stops them too
        items.push_back({.label = "Close Background", .onClick = [this] {
                             std::lock_guard lock(hostMutex);
                             closeBackground();
                         }});
    }
    imshell::tray::Set({.tooltip = "ImCode",
                        .icon = {icon ? icon->data : nullptr, icon ? icon->size : 0},
                        .items = items,
                        .onActivate = [] { imshell::ShowWindow(); }});
}

void App::setup() {
    static const ImWchar iconRanges[] = {ICON_MIN_FA, ICON_MAX_16_FA, 0};
    const float textSize = TARGET_OS_IPHONE ? 16.5f : 15.0f; // a little larger on a phone held at arm's length
    if (const EmbeddedFont* thai = findEmbeddedFont("NotoSansThai-Regular")) {
        imshell::SetEmbeddedThaiFont(thai->data, thai->size); // used only when the system has no Thai font
    }
    const EmbeddedFont* text = findEmbeddedFont("JetBrainsMono-Medium");
    const EmbeddedFont* icons = findEmbeddedFont("fa-solid-900");
    ImFont* base = nullptr;
    if (text && icons) {
        base = imshell::AddFont({{text->data, text->size}, {icons->data, icons->size, iconRanges, true}},
                        textSize);
    }
#if TARGET_OS_IPHONE
    // the phone list keeps the desktop face; its large title is the bold weight
    const EmbeddedFont* bold = findEmbeddedFont("JetBrainsMono-Bold");
    if (base && bold && icons) {
        phoneFont = base;
        phoneBold = imshell::AddFont({{bold->data, bold->size}, {icons->data, icons->size, iconRanges, true}}, textSize, false, false);
    }
#endif
    // replies: our fonts, our colours for code, icon glyphs on the copy button
    auto face = [](const char* name) {
        const EmbeddedFont* font = findEmbeddedFont(name);
        return font ? imshell::Markdown::Font{font->data, font->size} : imshell::Markdown::Font{};
    };
    {
        const std::string thaiFile = imshell::SystemThaiFontPath();
        trace::event("font.fallback", std::format("script=thai source={} file={}", thaiFile.empty() ? "embedded" : "system", thaiFile));
    }
    // the keyboard path of the window says what it does (compositions, focus, a return the input method took) in the trace
    imshell::SetInputDiagnostics([](const char* what, const char* detail) { trace::event(what, detail); });
    imshell::Markdown::Configure({.regular = face("JetBrainsMono-Medium"),
                                  .bold = face("JetBrainsMono-Bold"),
                                  .italic = face("JetBrainsMono-MediumItalic"),
                                  .boldItalic = face("JetBrainsMono-BoldItalic"),
                                  .code = face("JetBrainsMono-Medium"),
                                  .highlighter = [](const std::string& language) {
                                      return codeColors(fenceLang(language));
                                  },
                                  .copyIcon = icon::copy(),
                                  .copiedIcon = icon::check(),
                                  .openLink = [this](const std::string& url) { // in the struct's order: msvc requires it
                                      return followLink(url);
                                  }});
    AcpHost::setWake([this] {
        imshell::requestFrames();
        hostWake.notify_one();
    });
    // IMCODE_DATA_DIR: another folder for the saved data (a second profile, ui checks)
    const char* dataDir = std::getenv("IMCODE_DATA_DIR");
    const std::filesystem::path dir = dataDir ? dataDir : imshell::DataDir("imcode");
    AcpRegistry::setInstallRoot(dir / "agents");
    History::setCacheDir(dir / "remote-cache");
    if (const char* ms = std::getenv("IMCODE_DEV_REMOTE_MS"); ms && *ms) { // ui checks: a host that answers nothing, slowly
        History::setRunner([wait = std::atoi(ms)](const std::string&, const std::string&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(wait));
            return std::string();
        });
    }
    trace::open(dir);
    trace::event("start", std::format("data={}", dir.string()));
    traceEnvironment(dir);
    acp::setLogger([](acp::LogLevel level, const std::string& message) {
        if (level >= acp::LogLevel::Warn) {
            trace::warn("acp", message.substr(0, 300));
        } else {
            trace::event("acp", message.substr(0, 300));
        }
    });
    dataDir_ = dir;
    data = Store::load(dataDir_);
    // IMCODE_ATTACH=1/0 forces it; headless checks run their threads in the window
    const char* attachEnv = std::getenv("IMCODE_ATTACH");
    if (attachEnv ? attachEnv[0] != '0' : (data.keepWorking && !std::getenv("IMCODE_SHOT"))) {
        attach();
    }
    sidebarWidth = data.sidebarWidth;
    files.width = data.filesWidth;
    files.treeWidth = data.treeWidth;
    terminalHeight = data.terminalHeight;
    applyTheme(data.theme);
    project = data.projects.empty() ? -1 : 0;
    filterForMachine(data.machine, data.filter); // what the working machine was last filtered to
    if (filterProject >= 0) {
        project = filterProject; // new threads go where the list is filtered
    }
    startScan();
    // a new thread at launch, in the project (and with the agent) of the thread that was open
    // last; the old threads stay in the list, opened when picked
    // shortcut: a second window when the app already runs; hand the folder to the running one when that matters
    if (!openFolder.empty() && data.onboarded) {
        newThread(addProject("", openFolder));
    } else if (data.onboarded && !data.projects.empty() && !std::getenv("IMCODE_DEV_SEND")) {
        int where = 0;
        std::string agent;
        for (const auto& t : data.threads) {
            if (!data.lastSession.empty() && t->sessionId == data.lastSession) {
                where = addProject(t->host, t->projectDir());
                agent = t->agentId;
            }
        }
        if (agent.empty() || !AcpAgents::find(agent) ||
            std::ranges::none_of(agentsOn(), [&](const AcpAgentDef* d) { return d->id == agent; })) {
            agent = ""; // newThread picks the first agent that is on
        }
        // the working machine: new threads start there. with no project on it yet, none starts
        // (a thread elsewhere would make that machine the working one no more)
        if (data.projects[where].host != data.machine) {
            where = projectOn(data.machine);
        }
        if (where >= 0) {
            // the empty thread an earlier launch made (a long-lived core keeps it, the saved state too): used again, not stacked
            const Store::Project& at = data.projects[where];
            const auto spare = std::ranges::find_if(data.threads, [&](const auto& t) {
                return !t->archived && t->title.empty() && t->sessionId.empty() && t->items.empty() && t->host == at.host && t->projectDir() == at.cwd &&
                       (agent.empty() || t->agentId == agent);
            });
            if (spare != data.threads.end()) {
                select(static_cast<int>(spare - data.threads.begin()));
            } else {
                newThread(where, agent);
            }
        }
    }
    // ui checks: IMCODE_DEV_SEND=<text> starts a thread in the first project before any frame
    if (const char* text = std::getenv("IMCODE_DEV_SEND"); text && !data.projects.empty()) {
        const Store::Project& p = data.projects.front();
        data.threads.push_back(std::make_unique<Thread>(p.cwd, agentsOn().front()->id, p.host));
        data.threads.back()->send(text);
    }
    host = std::thread([this] { hostLoop(); });
}

void App::agentIcon(const std::string& agentId, float size, float rowHeight) {
    // an item as tall as its row, the mark drawn in its middle: no cursor nudging, which
    // drifts by a pixel or two against buttons
    const float height = rowHeight > 0 ? rowHeight : ImGui::GetTextLineHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size, height));
    agentIconAt(agentId, ImVec2(at.x, std::floor(at.y + (height - size) * 0.5f)), size);
}

void App::agentIconAt(const std::string& agentId, ImVec2 min, float size) {
    auto it = icons.find(agentId);
    if (it == icons.end()) {
        const EmbeddedImage* image = findEmbeddedImage(("agent-" + agentId).c_str());
        const ImTextureID texture =
            image && upload ? imshell::LoadTexture(image->data, image->size, upload) : ImTextureID{};
        it = icons.emplace(agentId, texture).first;
    }
    // the agent's own colour where its mark has one; the others are drawn like text
    static const std::map<std::string, ImVec4> brand = {
        {"claude-code", ImVec4(0.85f, 0.47f, 0.34f, 1)}, // #d97757
        {"gemini", ImVec4(0.28f, 0.59f, 0.89f, 1)},      // #4796e3
        {"antigravity-acp", ImVec4(0.26f, 0.52f, 0.96f, 1)},
    };
    ImVec4 tint = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    if (const auto colour = brand.find(agentId); colour != brand.end()) {
        tint = colour->second;
    }
    if (it->second == ImTextureID{}) {
        ImGui::GetWindowDrawList()->AddText(min, ImGui::GetColorU32(tint), icon::robot());
        return;
    }
    ImGui::GetWindowDrawList()->AddImage(it->second, min, ImVec2(min.x + size, min.y + size), ImVec2(0, 0),
                                         ImVec2(1, 1), ImGui::GetColorU32(tint));
}

void App::projectPopup() {
    const Colors colors = themeColors();
    ImGui::SetNextWindowSize(ImVec2(std::min(380.0f, ImGui::GetIO().DisplaySize.x - 16), 0)); // a phone is narrower than 380
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    const bool shown = ImGui::BeginPopup("projects");
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    if (!shown) {
        return;
    }
    const float line = ImGui::GetTextLineHeight();
    // the text cut with dots to fit a width, on a character boundary
    const auto fit = [](std::string text, float room) {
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
    auto row = [&](const std::string& id, const char* icon, const std::string& title,
                   const std::string& detail, bool chosen) {
        const ImVec2 at = ImGui::GetCursorPos();
        const float room = ImGui::GetContentRegionAvail().x - 38 - 8; // the text column
        const float height = detail.empty() ? line + 12 : line * 2 + 14;
        const bool clicked = rowButton(("##" + id).c_str(), chosen, height);
        const ImVec2 next = ImGui::GetCursorPos();
        ImGui::SetCursorPos(ImVec2(at.x + 10, at.y + 6));
        ImGui::TextColored(colors.subtext0, "%s", icon);
        ImGui::SameLine(at.x + 38);
        ImGui::TextUnformatted(fit(title, room).c_str());
        if (!detail.empty()) {
            ImGui::SetCursorPos(ImVec2(at.x + 38, at.y + 6 + line + 2));
            ImGui::TextColored(colors.overlay1, "%s", fit(detail, room).c_str());
        }
        ImGui::SetCursorPos(ImVec2(next.x, next.y - ImGui::GetStyle().ItemSpacing.y + 2));
        ImGui::Dummy(ImVec2(0, 0)); // imgui wants an item after a cursor move
        return clicked;
    };
    for (int i = 0; i < static_cast<int>(data.projects.size()); ++i) {
        const Store::Project& p = data.projects[i];
        if (row(std::to_string(i), p.host.empty() ? icon::folder() : icon::server(),
                std::filesystem::path(p.cwd).filename().string(),
                p.host.empty() ? p.cwd : p.host + ":" + p.cwd, i == project)) {
            switchProjectTo = i;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::Separator();
    if (row("add", icon::folder_plus(), "Add project...", "", false)) {
        paletteOpen();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void App::applyTheme(const std::string& id) {
    const auto themes = imshell::Themes();
    const auto at = std::ranges::find(themes, id, &imshell::Theme::id);
    imshell::SetTheme(at != themes.end() ? *at : themes[0]);
    ImGui::GetStyle().ScrollbarSize = 8; // thin: the lists are narrow and many
    ImGui::GetStyle().FrameRounding = Round::Row; // buttons, inputs, hover fills: one radius
    ImGui::GetStyle().GrabRounding = Round::Row;
    data.theme = imshell::CurrentTheme().id;
}

void App::startScan() {
    scanOp.start([] {
        Scan out;
        // the cli each agent wraps: installed means the user works with it
        static const std::pair<const char*, const char*> clis[] = {{"claude-code", "claude"},
                                                                   {"codex", "codex"},
                                                                   {"gemini", "gemini"},
                                                                   {"grok", "grok"},
                                                                   {"cursor", "cursor-agent"}};
        for (const auto& def : AcpAgents::catalog()) {
            // an npm agent needs only bun, which the app fetches by itself when a thread starts
            out.ready.push_back(!def.npmPackage.empty() || AcpAgents::resolveInvocation(def).has_value());
            const auto cli = std::ranges::find(clis, def.id, [](const auto& c) {
                return std::string(c.first);
            });
            out.detected.push_back(cli != std::end(clis) &&
                                   AcpAgents::locateExecutable(cli->second).has_value());
        }
        out.history = History::scan();
        return out;
    });
}

void App::openFile(const std::string& path) {
    dropped.push_back(path); // ui thread only; handleDrops() places it once the frame shows what is under the pointer
    imshell::requestFrames();
}

bool App::wantsFrames() {
    // called by the loop, outside a frame: the host may be changing the threads
    std::unique_lock lock(hostMutex, std::try_to_lock);
    if (!lock) {
        return true;
    }
    return scanOp.isRunning() || palette.op.isRunning() || registry.isBusy() ||
           gitOp.isRunning() || picker.op.isRunning() || files.listOp.isRunning() || files.indexOp.isRunning() || files.readOp.isRunning() ||
           std::ranges::any_of(data.threads,
                               [](const auto& t) { return t->busy() || t->starting(); });
}

void App::save() {
    data.sidebarWidth = sidebarWidth;
    data.filesWidth = files.width;
    data.treeWidth = files.treeWidth;
    data.terminalHeight = terminalHeight;
    if (client) { // the core keeps the threads: this window saves its own settings
        Store::saveSettings(dataDir_, data);
        pushState();
        return;
    }
    Store::save(dataDir_, data);
}

// the threads run in a core (started when none runs) and this window mirrors them
bool App::attach() {
    const auto fd = CoreServer::attach(dataDir_, true);
    if (fd < 0) {
        trace::warn("core", "no core to attach to: the threads run in this window");
        return false;
    }
    link = std::make_unique<CoreLink>(fd);
    link->onArrive = [] { AcpHost::wake(); };
    client = std::make_unique<CoreClient>(data, [this](const std::string& line) { link->write(line); });
    client->onRemoved = [this](Thread& t) { forgetThread(&t); };
    client->onState = [this] { lastState = Store::stateJson(data); };
    data.threads.clear(); // the core's are the ones that count
    client->start();
    for (int i = 0; i < 600 && !client->ready() && !link->closed(); ++i) { // up to 3 s for the first snapshot
        for (const auto& line : link->take()) {
            client->feed(line);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!client->ready()) {
        trace::warn("core", "the core did not answer: the threads run in this window");
        client.reset();
        link.reset();
        data = Store::load(dataDir_);
        return false;
    }
    return true;
}

void App::pushState() {
    if (!client || !client->ready()) {
        return;
    }
    const nlohmann::json now = Store::stateJson(data);
    if (now != lastState) {
        lastState = now;
        client->request("state.set", now);
    }
}

RemoteCore* App::remoteFor(const std::string& host) const {
    const auto it = std::ranges::find_if(remotes, [&](const auto& r) { return r->host() == host && r->ready(); });
    return it == remotes.end() ? nullptr : it->get();
}

Thread* App::addThread(std::unique_ptr<Thread> t, std::function<void(Thread&)> then) {
    if (!client) {
        Thread* ref = t.get();
        data.threads.push_back(std::move(t));
        if (then) {
            then(*ref);
        }
        return ref;
    }
    nlohmann::json params = {{"cwd", t->cwd}, {"agent", t->agentId}, {"host", t->host}, {"root", t->root}, {"title", t->title},
                             {"session", t->sessionId}, {"updated", t->updatedAt}, {"worktree", t->wantWorktree}, {"wanted", t->wanted}};
    if (RemoteCore* remote = remoteFor(t->host)) { // a machine with a core of its own runs the thread there, so it outlives the connection
        params["host"] = "";                       // there it is local
        remote->client().create(std::move(params), std::move(then));
    } else {
        client->create(std::move(params), std::move(then));
    }
    return nullptr;
}

void App::forgetThread(Thread* t) {
    closeTerminal(t, "thread-deleted");
    views.erase(t);
    const auto at = std::ranges::find_if(data.threads, [&](const auto& owned) { return owned.get() == t; });
    if (at == data.threads.end()) {
        return;
    }
    const int i = static_cast<int>(at - data.threads.begin());
    current = i == current ? -1 : current - (i < current ? 1 : 0);
}

void App::selectThread(const Thread& t) {
    const auto at = std::ranges::find_if(data.threads, [&](const auto& owned) { return owned.get() == &t; });
    if (at != data.threads.end()) {
        select(static_cast<int>(at - data.threads.begin()));
    }
}

bool App::agentOn(const std::string& id) const {
    return std::ranges::find(data.agents, id) != data.agents.end();
}

std::vector<const AcpAgentDef*> App::agentsOn() const {
    std::vector<const AcpAgentDef*> out;
    for (const auto& def : AcpAgents::catalog()) {
        if (agentOn(def.id) || data.agents.empty()) {
            out.push_back(&def);
        }
    }
    return out;
}

void App::dropDraft() {
    if (current >= 0 && data.threads[current]->title.empty()) {
        if (data.threads[current]->mirrored()) { // the core removes it and says so: erasing it here would leave the core's events pointing at a freed thread
            data.threads[current]->requestRemove();
            return;
        }
        closeTerminal(data.threads[current].get(), "draft-dropped");
        views.erase(data.threads[current].get());
        data.threads.erase(data.threads.begin() + current); // stops its agent
        current = -1;
        save();
    }
}

void App::select(int index) {
    const int from = current;
    const bool switched = index != current;
    if (index >= 0 && index < static_cast<int>(data.threads.size())) {
        const Thread& to = *data.threads[index];
        trace::event("select-thread", std::format("#{} agent={} items={} agent-running={} host={}", index, to.agentId,
                                                   to.items.size(), to.hasAgent(), to.host.empty() ? "local" : to.host));
    }
    if (index != current && current >= 0 && current < static_cast<int>(data.threads.size())) {
        data.threads[current]->leftAt = ++leaveCount_;
        terminalShown[data.threads[current].get()] = terminalOpen;
        ViewState& left = views[data.threads[current].get()];
        left.draft = input;
        left.attachments = attachments;
        left.caret = picker.caret;
        left.selA = picker.selA;
        left.selB = picker.selB;
        // the last few idle agents stay running: opening one again is instant, not a new process
        // replaying the whole conversation. older ones are freed (a process each, and the
        // conversation is then free for the agent's cli)
        constexpr size_t warm = 3; // shortcut: a fixed count, not memory-aware; make it a setting if hosts run out
        std::vector<Thread*> idle;
        for (const auto& t : data.threads) {
            if (t->hasAgent() && t.get() != (index >= 0 ? data.threads[index].get() : nullptr)) {
                idle.push_back(t.get());
            }
        }
        std::ranges::sort(idle, std::greater{}, &Thread::leftAt);
        for (size_t i = warm; i < idle.size(); ++i) {
            idle[i]->release();
        }
        if (!data.threads[current]->hasAgent()) {
            data.threads[current]->release(); // a followed transcript is dropped as before
        }
    }
    if (index != current) {
        const Thread* keep = index >= 0 ? data.threads[index].get() : nullptr;
        dropDraft();
        index = -1;
        for (int i = 0; keep && i < static_cast<int>(data.threads.size()); ++i) {
            if (data.threads[i].get() == keep) {
                index = i; // the draft before it is gone
            }
        }
    }
    current = index;
    terminalOpen = index >= 0 && terminalShown[data.threads[index].get()]; // a thread without a terminal shows no panel
    sidebarOpen = false;
    shownRevision = -3;
    focusInput = true;
    if (switched && index >= 0) {
        // this thread's draft and place, as they were left
        const Thread* to = data.threads[index].get();
        const auto seen = views.find(to);
        const ViewState v = seen == views.end() ? ViewState{} : seen->second;
        picker.replace = v.draft;
        picker.setCaret = std::array<int, 3>{v.caret, v.selA, v.selB};
        attachments = v.attachments;
        const bool restoring = seen != views.end() && !v.atBottom;
        if (restoring) {
            restoreScroll = v.scrollY;
            shownRevision = 0; // not to the newest
        }
        trace::event("thread.switch", std::format("from={} to={} restored_scroll={} cached={}", from, index,
                                                    restoring ? std::to_string(static_cast<int>(v.scrollY)) : "bottom", !to->items.empty()));
    }
    if (index >= 0) {
        Thread& t = *data.threads[index];
        project = addProject(t.host, t.projectDir());
        setExpanded("m:" + t.host, true); // the tree shows where it is
        setExpanded("p:" + t.host + "\n" + t.projectDir(), true);
        t.open();
        if (!t.sessionId.empty() && t.sessionId != data.lastSession) {
            data.lastSession = t.sessionId;
            save();
        }
    }
}

int App::addProject(const std::string& host, const std::string& cwd) {
    const Store::Project p{host, cwd};
    auto it = std::ranges::find(data.projects, p);
    if (it == data.projects.end()) {
        data.projects.push_back(p);
        if (!host.empty()) {
            remoteHistoryWant = host; // look for its earlier sessions
        }
        save();
        return static_cast<int>(data.projects.size()) - 1;
    }
    return static_cast<int>(it - data.projects.begin());
}

void App::newThread(int projectIndex, std::string agentId, const char* via) {
    if (projectIndex < 0 || projectIndex >= static_cast<int>(data.projects.size())) {
        paletteOpen(); // a thread needs a folder first
        return;
    }
    const auto on = agentsOn();
    if (agentId.empty()) {
        // the last agent used (picked in the title bar or started with), else the first one turned on
        agentId = std::ranges::any_of(on, [&](const AcpAgentDef* d) { return d->id == data.lastAgent; }) ? data.lastAgent : on.front()->id;
    }
    const Store::Project p = data.projects[projectIndex];
    if (p.host != data.machine) { // the thread's machine becomes the working one, so it shows in the list
        data.machine = p.host;
        filterForMachine(p.host, data.filter);
        if (filterProject >= 0 && data.projects[filterProject] != p) {
            setFilter(-1, "switch", false); // the thread being opened is not in that project: its list shows all
        }
        save();
    }
    trace::act("new-thread", std::format("agent={} via={}", agentId, via));
    data.lastAgent = agentId;
    save();
    dropDraft();
    auto made = std::make_unique<Thread>(p.cwd, agentId, p.host);
    made->wanted = data.defaults[agentId];
    made->seedConfig(); // the picker shows the agent's last options with these laid over them
    project = projectIndex;
    addThread(std::move(made), [this](Thread& t) {
        current = -1;
        selectThread(t);
    });
}

namespace {
    long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
} // namespace

void App::hostLoop() {
    struct Seen {
        bool busy = false, needsAnswer = false;
    };
    std::map<const Thread*, Seen> seen;
    std::unique_lock lock(hostMutex);
    while (!hostStop) {
        bool changed = false;
        if (client) { // what the core sent; a dropped link is dialled again every two seconds, never by starting a core
            for (const auto& line : link->take()) {
                client->feed(line);
            }
            static long long redialAt = 0;
            if (link->closed() && nowMs() - redialAt > 2000) {
                redialAt = nowMs();
                client->lost();
                if (const auto fd = CoreServer::attach(dataDir_, false); fd >= 0) {
                    link = std::make_unique<CoreLink>(fd);
                    link->onArrive = [] { AcpHost::wake(); };
                    client->start();
                }
            }
        }
        if (client) { // a core on each machine the app knows: its threads run there and outlive the connection
            std::set<std::string> hosts(data.machines.begin(), data.machines.end());
            for (const auto& p : data.projects) {
                hosts.insert(p.host);
            }
            hosts.erase("");
            for (const auto& host : hosts) {
                if (std::ranges::none_of(remotes, [&](const auto& r) { return r->host() == host; })) {
                    remotes.push_back(std::make_unique<RemoteCore>(host, data));
                    remotes.back()->client().onRemoved = [this](Thread& t) { forgetThread(&t); };
                }
            }
            for (auto& remote : remotes) {
                remote->poll();
            }
        }
        // sessions an agent reported for its folder, and the thread that asked
        std::vector<acp::SessionInfo> fresh;
        const Thread* from = nullptr;
        const bool watched = nowMs() - lastFrameMs < 1500;
        std::map<const Thread*, Seen> now;
        for (auto& t : data.threads) {
            {
                const double polledAt = trace::nowMs();
                trace::Span polled("poll", cut(t->title, 24), 5);
                t->poll(); // every thread, shown or not
                if (const double took = trace::nowMs() - polledAt; took > 5) {
                    hostLastSlow = std::format("poll of '{}' ({:.0f} ms)", cut(t->title, 24), took);
                }
            }
            changed |= t->takeChanged();
            for (auto& [id, value] : std::exchange(t->picked, {})) {
                data.defaults[t->agentId][id] = value;
            }
            fresh.insert(fresh.end(), std::make_move_iterator(t->found.begin()),
                         std::make_move_iterator(t->found.end()));
            if (!t->found.empty()) {
                from = t.get();
                t->found.clear();
            }
            const Seen state{t->busy(), t->needsAnswer()};
            const auto before = seen.find(t.get());
            // tell the user what they did not see happen: the window in the background, or another
            // thread than the open one
            const bool open = current >= 0 && current < static_cast<int>(data.threads.size()) && data.threads[current] == t;
            if ((!watched || (data.notifyOthers && !open)) && before != seen.end() && !t->title.empty()) {
                if (data.notifyAnswer && state.needsAnswer && !before->second.needsAnswer) {
                    notify(t->sessionId, "Needs your answer", t->title);
                } else if (data.notifyFinished && before->second.busy && !state.busy && !state.needsAnswer) {
                    notify(t->sessionId, "Finished", t->title);
                }
            }
            now[t.get()] = state;
        }
        // the icon counts the threads waiting for an answer
        static int badge = -1;
        const int waiting = static_cast<int>(std::ranges::count_if(now, [](const auto& s) { return s.second.needsAnswer; }));
        if (waiting != std::exchange(badge, waiting)) {
            imshell::notifications::SetBadge(waiting);
        }
        seen = std::move(now);
        // each one not listed yet becomes a thread of the same project and agent: what was
        // started in a terminal can be continued here
        for (const auto& session : from ? fresh : std::vector<acp::SessionInfo>{}) {
            const bool have = std::ranges::any_of(data.threads, [&](const auto& t) {
                return t->sessionId == session.sessionId;
            });
            if (have || session.sessionId.empty() || session.title.empty()) {
                continue;
            }
            auto thread = std::make_unique<Thread>(from->cwd, from->agentId, from->host);
            thread->root = from->root;
            thread->title = cut(session.title, 80);
            thread->sessionId = session.sessionId;
            // "2026-11-11T02:07:30.123Z": to the second is enough to sort by
            std::tm when{};
            std::istringstream stamp(session.updatedAt);
            if (stamp >> std::get_time(&when, "%Y-%m-%dT%H:%M:%S")) {
                thread->updatedAt = timegm(&when);
            }
            addThread(std::move(thread));
            changed = true;
        }
        // a new thread gets its session id a moment after it is opened
        if (changed && current >= 0 && !data.threads[current]->sessionId.empty()) {
            data.lastSession = data.threads[current]->sessionId;
        }
        if (changed) {
            save();
            imshell::requestFrames();
        }
        // what the agents' clis did meanwhile (a conversation continued, a new one), every
        // minute: the list follows. sessions of this machine's projects only
        historyOp.check([&](std::vector<History::Found> found) {
            for (const auto& f : found) {
                const auto same = std::ranges::find_if(data.threads, [&](const auto& t) {
                    return t->host.empty() && t->sessionId == f.sessionId && t->agentId == f.agentId;
                });
                if (same != data.threads.end()) {
                    if (f.updatedAt > (*same)->updatedAt) {
                        (*same)->updatedAt = f.updatedAt;
                        changed = true;
                    }
                } else if (std::ranges::any_of(data.projects, [&](const auto& p) { return p.host.empty() && p.cwd == f.cwd; })) {
                    auto thread = std::make_unique<Thread>(f.cwd, f.agentId, "");
                    thread->title = f.title;
                    thread->sessionId = f.sessionId;
                    thread->updatedAt = f.updatedAt;
                    addThread(std::move(thread));
                    changed = true;
                }
            }
            if (changed) {
                save();
                imshell::requestFrames();
            }
        });
        if (!historyOp.isRunning() && nowMs() - historyAtMs > 60'000) {
            historyAtMs = nowMs();
            historyOp.start([] { return History::scan(); });
        }
        // the same for the ssh machines' projects: what was started or continued elsewhere (a terminal, another computer) is listed
        remoteHistoryOp.check([&](std::vector<History::Found> found) {
            bool added = false;
            for (const auto& f : found) {
                const bool known = std::ranges::any_of(data.threads, [&](const auto& t) {
                    return t->host == remoteHistoryHost && t->sessionId == f.sessionId && t->agentId == f.agentId;
                });
                if (known) {
                    continue;
                }
                auto thread = std::make_unique<Thread>(f.cwd, f.agentId, remoteHistoryHost);
                thread->title = f.title;
                thread->sessionId = f.sessionId;
                thread->updatedAt = f.updatedAt;
                addThread(std::move(thread));
                added = true;
            }
            trace::event("history.remote", std::format("host={} found={} added={}", remoteHistoryHost, found.size(), added));
            if (added) {
                save();
                imshell::requestFrames();
            }
        });
        if (!remoteHistoryOp.isRunning() && (!remoteHistoryWant.empty() || nowMs() - remoteHistoryAtMs > 300'000)) {
            std::vector<std::string> hosts;
            for (const auto& p : data.projects) {
                if (!p.host.empty() && Ssh::connected(p.host) && std::ranges::find(hosts, p.host) == hosts.end()) {
                    hosts.push_back(p.host);
                }
            }
            std::string pick = std::exchange(remoteHistoryWant, {});
            if (pick.empty() && !hosts.empty()) {
                pick = hosts[remoteHistoryNext++ % hosts.size()];
            }
            if (!pick.empty() && Ssh::connected(pick)) {
                remoteHistoryAtMs = nowMs();
                remoteHistoryHost = pick;
                std::vector<std::string> cwds;
                for (const auto& p : data.projects) {
                    if (p.host == pick) {
                        cwds.push_back(p.cwd);
                    }
                }
                remoteHistoryOp.start([pick, cwds] { return History::scanRemoteProjects(pick, cwds); });
            } else if (!pick.empty()) {
                remoteHistoryWant = pick; // not connected yet: when it is
            }
        }
        // an idle loop draws nothing, so a caret would stay in whichever phase it was last drawn: beat a few frames while one is typed in
        if (static long long blinkAt = 0; textInput && nowMs() - blinkAt >= 400) {
            blinkAt = nowMs();
            imshell::requestFrames(std::chrono::milliseconds(80));
        }
        watchSleep();
        hostWake.wait_for(lock, std::chrono::milliseconds(250));
    }
}

void App::stopHost() {
    hostStop = true;
    hostWake.notify_one();
    if (host.joinable()) {
        host.join();
    }
}

#ifdef __APPLE__
#include <mach/mach.h>
#endif

// resident memory of this process in MB, -1 where not known
static long residentMb() {
#ifdef __APPLE__
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<long>(info.resident_size >> 20);
    }
#elif defined(__linux__)
    if (std::ifstream statm("/proc/self/statm"); statm) {
        long pages = 0, resident = 0;
        statm >> pages >> resident;
        return resident * sysconf(_SC_PAGESIZE) >> 20;
    }
#endif
    return -1;
}

// the user's session as plain lines: what changed (act), and every minute how things stand (state, res).
// the key or click behind a change is named. never text, only counts and names of things
void App::traceState() {
    if (!trace::enabled()) {
        return;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const auto thread = [&](int i) -> const Thread* { return i >= 0 && i < static_cast<int>(data.threads.size()) ? data.threads[i].get() : nullptr; };
    const auto via = [&] {
        if (io.KeyCtrl || io.KeySuper) {
            for (int k = ImGuiKey_A; k <= ImGuiKey_Z; ++k) {
                if (ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), false)) {
                    return std::format("{}+{}", io.KeySuper ? "Cmd" : "Ctrl", ImGui::GetKeyName(static_cast<ImGuiKey>(k)));
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_GraveAccent, false)) {
                return std::format("{}+`", io.KeySuper ? "Cmd" : "Ctrl");
            }
        }
        return std::string(ImGui::IsMouseClicked(ImGuiMouseButton_Left) ? "click" : "other");
    };
    struct Seen {
        int current = -2, filter = -2, tab = 0;
        bool terminal = false, files = false, hidden = false, settings = false, focused = true;
    };
    static Seen seen;
    static double stateAt = -1e9; // the first frame snapshots
    const bool focused = !io.AppFocusLost;
    const bool settings = ImGui::IsPopupOpen("##settings");
    bool snapshot = false;
    static bool primed = false; // what is there at the start is state, not something the user did
    if (!std::exchange(primed, true)) {
        seen = {current, filterProject, files.tab, terminalOpen, files.open, data.sidebarHidden, settings, focused};
    }
    const auto changed = [&](const char* name, const std::string& detail) {
        trace::act(name, detail + " via=" + via());
    };
    if (current != seen.current) {
        const Thread* to = thread(current);
        trace::act("thread-switch", std::format("from={} to={} host={} agent={} via={}", seen.current, current,
                                                 to ? (to->host.empty() ? "local" : to->host) : "-", to ? to->agentId : "-", via()));
        seen.current = current;
    }
    if (terminalOpen != seen.terminal) {
        changed("terminal", terminalOpen ? "opened" : "closed");
        seen.terminal = terminalOpen;
    }
    if (files.open != seen.files || (files.open && files.tab != seen.tab)) {
        changed(files.tab == 1 ? "changes-panel" : "files-panel", files.open ? "opened" : "closed");
        seen.files = files.open;
        seen.tab = files.tab;
    }
    if (data.sidebarHidden != seen.hidden) {
        changed("sidebar", data.sidebarHidden ? "hidden" : "shown");
        seen.hidden = data.sidebarHidden;
    }
    if (settings != seen.settings) {
        changed("settings", settings ? "opened" : "closed");
        seen.settings = settings;
    }
    if (focused != seen.focused) { // the user works by switching apps
        trace::act("window", focused ? "focus-gained" : "focus-lost");
        seen.focused = focused;
        snapshot = true;
    }
    if (focused && (snapshot || trace::nowMs() - stateAt > 60'000)) {
        stateAt = trace::nowMs();
        int running = 0, idle = 0, starting = 0, watching = 0;
        std::set<std::string> hosts;
        for (const auto& t : data.threads) {
            watching += t->watching();
            if (t->hasAgent()) {
                (t->starting() ? starting : t->busy() ? running : idle) += 1;
            }
            if (!t->host.empty() && Ssh::connected(t->host)) {
                hosts.insert(t->host);
            }
        }
        const Thread* shown = thread(current);
        trace::line(std::format("state  window={:.0f}x{:.0f} sidebar={} panel={}{} threads={} selected={} host={} agents=running:{} idle:{} starting:{} focused={}",
                                io.DisplaySize.x, io.DisplaySize.y, data.sidebarHidden ? "hidden" : "shown",
                                files.open ? (files.tab == 1 ? "changes" : "files") : "none", terminalOpen ? "+terminal" : "",
                                data.threads.size(), current, shown ? (shown->host.empty() ? "local" : shown->host) : "-", running, idle,
                                starting, focused));
        trace::line(std::format("res  rss={}MB agent-processes={} ssh-sessions={} watches={}", residentMb(), running + idle + starting,
                                hosts.size(), watching));
    }
}

// a burst of conversation width changes (a divider dragged): how many frames drew, the longest wait
// between two, and the slowest, said once it stops. a long gap with a small cost is the frame pacing,
// a large cost is the layout
static void traceResize(double frameFrom, float width) {
    static struct {
        bool on = false;
        float width = -1, from = 0;
        double startedAt = 0, lastChange = 0, prevStart = 0, maxGap = 0, maxCost = 0, sumCost = 0;
        int frames = 0, late = 0;
    } r;
    const double now = trace::nowMs();
    const double gap = r.prevStart > 0 ? frameFrom - r.prevStart : 0;
    r.prevStart = frameFrom;
    if (width >= 0 && r.width >= 0 && std::abs(width - r.width) > 0.5f) {
        if (!r.on) {
            r = {.on = true, .width = r.width, .from = r.width, .startedAt = frameFrom, .prevStart = frameFrom};
        }
        r.lastChange = now;
    }
    if (width >= 0) {
        r.width = width;
    }
    if (!r.on) {
        return;
    }
    r.frames += 1;
    r.maxGap = std::max(r.maxGap, gap);
    r.late += gap > 25;
    r.maxCost = std::max(r.maxCost, now - frameFrom);
    r.sumCost += now - frameFrom;
    if (now - r.lastChange < 300) {
        imshell::requestFrames(std::chrono::milliseconds(300)); // so the end is seen
        return;
    }
    trace::line(std::format("resize  width={:.0f}->{:.0f} over={:.0f}ms frames={} late(>25ms)={} max-gap={:.1f}ms max-cost={:.1f}ms avg-cost={:.2f}ms",
                            r.from, r.width, r.lastChange - r.startedAt, r.frames, r.late, r.maxGap, r.maxCost,
                            r.sumCost / std::max(1, r.frames)));
    r.on = false;
}

// the host of the open thread (else a connected one) is tested off the ui thread; a dropped
// connection is opened again and its threads' agents resume under what is on screen
void App::linkCheck(const char* cause) {
    if (linkBusy) {
        return;
    }
    const Thread* shown = (current >= 0 && current < static_cast<int>(data.threads.size()) ? data.threads[current].get() : nullptr);
    std::string host = shown ? shown->host : "";
    for (const auto& t : data.threads) {
        if (host.empty() && !t->host.empty() && Ssh::connected(t->host)) {
            host = t->host;
        }
    }
    if (host.empty()) {
        return;
    }
    linkHost = host;
    setHostLink(host, "connecting", std::string("reconnect: ") + cause);
    linkCause = cause;
    linkStartMs = static_cast<long long>(trace::nowMs());
    linkDone = false;
    linkBusy = true;
    std::thread([this, host] {
        std::string error;
        const bool ok = Ssh::check(host, error);
        linkError = error;
        linkOk = ok;
        linkDone = true;
    }).detach();
}

// the machine woke: how long it slept is the sleep counter's step. checked from the host thread, which runs without frames
void App::watchSleep() {
    static double last = trace::sleptMs();
    const double now = trace::sleptMs();
    if (now - last > 5000) {
        trace::event("wake", std::format("slept_ms={:.0f} wall={}", now - last, trace::wallClock()));
        wokePending = true;
        imshell::requestFrames();
    }
    last = now;
    // a connection that went away while nobody looked: say so once (the sidebar only notices when it draws)
    for (auto& entry : hostLinks) {
        if (entry.second.state == "connected" && !Ssh::connected(entry.first)) {
            setHostLink(entry.first, "dropped", "connection lost");
        }
    }
}

void App::wakeProbe() {
    std::set<std::string> hosts;
    const Thread* shown = (current >= 0 && current < static_cast<int>(data.threads.size()) ? data.threads[current].get() : nullptr);
    for (const auto& t : data.threads) {
        if (!t->host.empty() && (t->hasAgent() || t.get() == shown || Ssh::connected(t->host))) {
            hosts.insert(t->host);
        }
    }
    for (const auto& host : hosts) {
        if (!wakeBusy.insert(host).second) {
            continue;
        }
        setHostLink(host, "connecting", "wake");
        std::thread([this, host] {
            std::string error;
            const double from = trace::nowMs();
            const bool ok = Ssh::check(host, error, 4000);
            trace::event("wake.probe", std::format("host={} {} {:.0f} ms", host, ok ? "ready" : "failed: " + error, trace::nowMs() - from));
            {
                std::lock_guard lock(wakeMutex);
                wakeDone.push_back({host, ok, error});
            }
            imshell::requestFrames();
        }).detach();
    }
}

void App::setHostLink(const std::string& host, const char* state, const std::string& reason) {
    auto& link = hostLinks[host];
    if (link.state == state && link.reason == reason) {
        return;
    }
    link = {state, reason};
    trace::event("ssh.state", std::format("{} {} reason={}", host, state, reason));
}

App::HostLink App::hostStatus(const std::string& host) const {
    if (Ssh::connected(host)) {
        return {"connected", ""};
    }
    const auto at = hostLinks.find(host);
    return at == hostLinks.end() ? HostLink{} : at->second;
}

void App::linkPoll() {
    std::vector<WakeResult> got;
    {
        std::lock_guard lock(wakeMutex);
        got.swap(wakeDone);
    }
    for (const auto& r : got) {
        wakeBusy.erase(r.host);
        setHostLink(r.host, r.ok ? "connected" : "failed", r.ok ? "" : r.error);
        for (const auto& t : data.threads) {
            if (t->host != r.host) {
                continue;
            }
            if (r.ok) {
                t->resumeIfDropped();
            } else if (current >= 0 && current < static_cast<int>(data.threads.size()) && t == data.threads[current]) {
                ui::Toast(("Cannot reach " + r.host + ": " + r.error).c_str(), ui::Tone::Danger, 6);
            }
        }
    }
    if (linkBusy) {
        imshell::requestFrames(std::chrono::milliseconds(200));
    }
    if (!linkDone.exchange(false)) {
        return;
    }
    linkBusy = false;
    trace::act("reconnect", std::format("cause={} host={} {} {}ms", linkCause, linkHost, linkOk ? "ready" : "failed: " + linkError,
                                        static_cast<long long>(trace::nowMs()) - linkStartMs));
    setHostLink(linkHost, linkOk ? "connected" : "failed", linkOk ? "" : linkError);
    for (const auto& t : data.threads) {
        if (t->host == linkHost) {
            if (linkOk) {
                t->resumeIfDropped();
            } else if (current >= 0 && current < static_cast<int>(data.threads.size()) && t == data.threads[current]) {
                ui::Toast(("Cannot reach " + linkHost + ": " + linkError).c_str(), ui::Tone::Danger, 6);
            }
        }
    }
}

#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
// the window as it was left: put back at launch (kept on a visible screen), saved a moment after it stops changing
static void restoreWindow(GLFWwindow* w, const std::vector<int>& rect) {
    if (!w || rect.size() != 4) {
        return;
    }
    int count = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    long best = 0;
    int area[4] = {};
    for (int i = 0; i < count; ++i) {
        int mx, my, mw, mh;
        glfwGetMonitorWorkarea(monitors[i], &mx, &my, &mw, &mh);
        const long overlap = static_cast<long>(std::max(0, std::min(rect[2] + rect[0], mx + mw) - std::max(rect[2], mx))) *
                             std::max(0, std::min(rect[3] + rect[1], my + mh) - std::max(rect[3], my));
        if (overlap > best) {
            best = overlap;
            area[0] = mx, area[1] = my, area[2] = mw, area[3] = mh;
        }
    }
    if (count > 0 && best < 100 * 100) {
        trace::event("window.restore", std::format("w={} h={} off-screen: kept the default place", rect[0], rect[1]));
        return; // that screen is gone
    }
    if (count == 0) { // no screen list (a session without a display): the rect as it was
        glfwSetWindowSize(w, rect[0], rect[1]);
        glfwSetWindowPos(w, rect[2], rect[3]);
        trace::event("window.restore", std::format("w={} h={} x={} y={}", rect[0], rect[1], rect[2], rect[3]));
        return;
    }
    const int width = std::min(rect[0], area[2]), height = std::min(rect[1], area[3]);
    const int x = std::clamp(rect[2], area[0], area[0] + area[2] - width), y = std::clamp(rect[3], area[1], area[1] + area[3] - height);
    glfwSetWindowSize(w, width, height);
    glfwSetWindowPos(w, x, y);
    trace::event("window.restore", std::format("w={} h={} x={} y={}", width, height, x, y));
}

void App::trackWindow() {
    GLFWwindow* w = shell ? shell->glfwWindow() : nullptr;
    if (!w || glfwGetWindowAttrib(w, GLFW_ICONIFIED) || glfwGetWindowAttrib(w, GLFW_MAXIMIZED)) {
        return;
    }
    std::vector<int> now(4);
    glfwGetWindowSize(w, &now[0], &now[1]);
    glfwGetWindowPos(w, &now[2], &now[3]);
    static std::vector<int> last;
    static double since = 0;
    if (now != last) {
        last = now;
        since = trace::nowMs();
        imshell::requestFrames(std::chrono::milliseconds(1000)); // a frame after it settles, to save
    } else if (now != data.window && trace::nowMs() - since > 800) {
        data.window = now;
        save();
    }
}
#endif

// what the ui thread is doing, for a frame that takes long (a stall is logged when it ends, and by the watchdog while it lasts)
static std::atomic<long long> gFrameStartMs{0};
static std::atomic<const char*> gPhase{""};

void App::frame() {
    trace::Span frameSpan("slow-frame", "", 30);
    gFrameStartMs = static_cast<long long>(trace::nowMs());
    gPhase = "start";
    static const bool watchdog = [] {
        std::thread([] {
            long long reported = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const long long began = gFrameStartMs;
                if (began > 0 && static_cast<long long>(trace::nowMs()) - began > 500 && reported != began) {
                    reported = began;
                    trace::warn("ui.stalled", std::format("for {} ms and still in the frame, in: {}", static_cast<long long>(trace::nowMs()) - began, gPhase.load()));
                }
            }
        }).detach();
        return true;
    }();
    (void)watchdog;
    struct StallEnd {
        double from = trace::nowMs();
        ~StallEnd() {
            gFrameStartMs = 0;
            if (const double took = trace::nowMs() - from; took > 150) {
                trace::warn("ui.stall", std::format("ms={:.0f} last-phase={}", took, gPhase.load()));
            }
        }
    } stallEnd;
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
    trackWindow();
#endif
    // one line a second while frames are drawn: how many, how long, how many missed 60 fps
    struct Tally {
        double windowFrom = trace::nowMs(), sum = 0, worst = 0;
        int count = 0, over = 0;
        void add(double took) {
            sum += took, worst = std::max(worst, took), count++, over += took > 16.7;
            if (const double now = trace::nowMs(); now - windowFrom >= 1000) {
                if (count >= 5) {
                    trace::line(std::format("frames  n={} avg={:.1f}ms max={:.1f}ms over16={}", count, sum / count, worst, over));
                }
                windowFrom = now, sum = worst = 0, count = over = 0;
            }
        }
    };
    static Tally tally;
    struct Timed {
        double from = trace::nowMs();
        ~Timed() {
            tally.add(trace::nowMs() - from);
        }
    } timed;
    gPhase = "waiting-for-host-lock";
    const double lockFrom = trace::nowMs();
    const double frameFrom = lockFrom;
    std::lock_guard lock(hostMutex);
    {
        // a wake from sleep: the system clock moved on while the steady one stood still
        using namespace std::chrono;
        static auto drift = system_clock::now().time_since_epoch() - steady_clock::now().time_since_epoch();
        static bool focusedBefore = true;
        const auto now = system_clock::now().time_since_epoch() - steady_clock::now().time_since_epoch();
        const bool woke = now - drift > seconds(10) || wokePending.exchange(false);
        drift = now;
        const bool focused = !ImGui::GetIO().AppFocusLost;
        if (woke) {
            wakeProbe();
        } else if (focused && !focusedBefore) {
            linkCheck("focus");
        }
        focusedBefore = focused;
        linkPoll();
    }
    if (const double waited = trace::nowMs() - lockFrom; waited > 8) {
        // the host thread held the lock: its last slow step is the likely cause
        trace::event("ui-waited-for-host", std::format("{:.1f} ms  cause: host thread's {}", waited, hostLastSlow));
        frameSpan.note(std::format("cause=host-lock {:.0f} ms ({})", waited, hostLastSlow));
    }
    gPhase = "frame-setup";
    lastFrameMs = nowMs();
    textInput = ImGui::GetIO().WantTextInput;
    syncModifiers();
    static bool trayMade = false;
    if (!std::exchange(trayMade, true)) {
        applyTray();
    }
    for (int i = 0; !pressedSession.empty() && i < static_cast<int>(data.threads.size()); ++i) {
        if (data.threads[i]->sessionId == pressedSession) {
            select(i);
        }
    }
    pressedSession.clear();
    gPhase = "polls";
    scanOp.check([this](Scan got) {
        scan = std::move(got);
        // first launch: the agents whose cli is here start turned on
        if (!scanned && !data.onboarded && data.agents.empty()) {
            const auto& catalog = AcpAgents::catalog();
            for (size_t i = 0; i < catalog.size(); ++i) {
                if (scan.ready[i] && scan.detected[i]) {
                    data.agents.push_back(catalog[i].id);
                }
            }
        }
        scanned = true;
    });
    pollInstall();
    filesPoll();
    watchPoll();
    attachPoll();
    gPhase = "warm-hosts";
    // a host the app is connected to: its newest threads are read quietly, one at a time, so a click finds them warm
    {
        static std::set<std::string> warmed;
        for (const auto& t : data.threads) {
            if (!t->host.empty() && Ssh::connected(t->host) && warmed.insert(t->host).second) {
                std::vector<const Thread*> mine;
                for (const auto& o : data.threads) {
                    if (o->host == t->host && !o->title.empty() && !o->archived) {
                        mine.push_back(o.get());
                    }
                }
                std::ranges::sort(mine, [](const Thread* a, const Thread* b) { return a->updatedAt > b->updatedAt; });
                for (size_t k = 0; k < std::min<size_t>(5, mine.size()); ++k) {
                    History::prefetch(mine[k]->host, mine[k]->agentId, mine[k]->cwd, mine[k]->sessionId);
                }
            }
        }
    }

    const Colors colors = themeColors();
    // without a window, and on ios (no title bar, a status bar above), the bar is a plain strip: with room where the
    // os buttons would be, and below the safe area
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const bool ownBar = headless || TARGET_OS_IPHONE;
    const imshell::Rect area = headless ? imshell::Rect{ImVec2(0, 0), display} : imshell::ContentRect();
    const imshell::Rect content = ownBar ? imshell::Rect{ImVec2(area.pos.x, area.pos.y + barHeight), ImVec2(area.size.x, area.size.y - barHeight)}
                                         : area;
    const bool narrow = content.size.x < 720; // one pane at a time
    if (TARGET_OS_IPHONE) { // the strips by the status bar and home indicator are the clear colour, the window background
        ImGui::GetStyle().Colors[ImGuiCol_WindowBg] = narrow && data.onboarded ? colors.mantle : imshell::CurrentTheme().background;
    }
    imshell::TitleBar bar{area.pos, ImVec2(area.size.x, barHeight), headless ? 78.0f : 12.0f, 0};
    if (ownBar) {
        ImGui::SetNextWindowPos(bar.pos);
        ImGui::SetNextWindowSize(bar.size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, (barHeight - ImGui::GetFrameHeight()) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(0, 0)); // the theme's 200 would make the bar a tall window that covers the content once clicked
        ImGui::Begin("##bar", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar(2);
        ImGui::SetCursorPosX(bar.leftInset);
    } else {
        bar = imshell::BeginTitleBar();
    }
    // the sidebar's colour behind its part of the bar: laid down now, its right edge set once this frame's width is known
    ImDrawList* barList = ImGui::GetWindowDrawList();
    const int barTone = data.onboarded ? barList->VtxBuffer.Size : -1;
    const int barRightTone = data.onboarded ? barList->VtxBuffer.Size + 4 : -1; // the files panel's, from its left edge on
    if (data.onboarded) {
        barList->AddRectFilled(bar.pos, ImVec2(bar.pos.x + 1, bar.pos.y + bar.size.y), ImGui::GetColorU32(colors.mantle));
        barList->AddRectFilled(ImVec2(display.x - 1, bar.pos.y), ImVec2(display.x, bar.pos.y + bar.size.y), ImGui::GetColorU32(colors.mantle));
    }
    float barLead = 0; // where the buttons on the left end, with their gap
    if (data.onboarded) {
        // the thread list's toggle, then the filter, add project and new thread: they stay when the list is hidden
        const bool listShown = narrow ? sidebarOpen : !data.sidebarHidden;
        const bool phoneList = TARGET_OS_IPHONE && narrow && phoneBold && (sidebarOpen || current < 0);
        if (!phoneList || current >= 0) {
            if (sidebarToggle(listShown)) {
                if (narrow) {
                    sidebarOpen = !sidebarOpen;
                } else {
                    data.sidebarHidden = !data.sidebarHidden;
                    save();
                }
            }
            if (ImGui::IsItemHovered()) {
                tip(listShown ? "Hide sidebar" : "Show sidebar");
            }
            ImGui::SameLine(0, 6);
        }
        if (phoneList) {
            // a large title at the left, the buttons at the right
            const float top = ImGui::GetCursorPosY();
            ImGui::SetCursorPosX(current >= 0 ? ImGui::GetCursorPosX() + 6 : 20);
            ImGui::PushFont(phoneBold, 24);
            ImGui::SetCursorPosY(top + barButtonSize().y * 0.5f - ImGui::GetTextLineHeight() * 0.5f - 6); // centred on the buttons; the glyphs sit 6 pt low in the line box
            ImGui::TextUnformatted("Threads");
            ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(display.x - (3 * barButtonSize().x + 2 * 6) - 14, top));
        }
        sidebarButtons();
        ImGui::SameLine(0, 12);
        barLead = ImGui::GetCursorScreenPos().x;
    }
    ImGui::AlignTextToFramePadding();
    if (data.onboarded && current >= 0 && !(TARGET_OS_IPHONE && narrow && phoneBold && sidebarOpen)) {
        // at the right end, before the os's own buttons
        ImGui::SameLine();
        ImGui::SetCursorScreenPos(ImVec2(bar.pos.x + bar.size.x - bar.rightInset - (3 * barButtonSize().x + 2 * 6 + 10),
                                         ImGui::GetCursorScreenPos().y));
        if (barButton(icon::terminal(), terminalOpen)) {
            toggleTerminal();
        }
        if (ImGui::IsItemHovered()) {
            tip("Terminal (Ctrl+`)");
        }
        ImGui::SameLine(0, 6);
        // files and changes share the right panel: a button opens its tab, or closes the panel when it is the one showing
        const auto panelButton = [&](const char* icon, int tab, const char* hint) {
            if (barButton(icon, files.open && files.tab == tab)) {
                if (files.open && files.tab == tab) {
                    files.open = false;
                } else {
                    files.open = true;
                    files.tab = tab;
                }
            }
            if (ImGui::IsItemHovered()) {
                tip("%s", hint);
            }
        };
        panelButton(icon::folder_tree(), 0, "Files (Ctrl+B)");
        ImGui::SameLine(0, 6);
        panelButton(icon::code_branch(), 1, "Changes");
    } else if (!(data.onboarded && TARGET_OS_IPHONE && narrow && phoneBold)) {
        ImGui::TextColored(colors.subtext0, "ImCode");
    }
    if (ownBar) {
        ImGui::End();
    } else {
        imshell::EndTitleBar();
    }

    ImGui::SetNextWindowPos(content.pos);
    ImGui::SetNextWindowSize(content.size);
    ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    // the sidebar is its own surface, edge to edge: laid down now, its right edge set when the layout has it
    ImDrawList* surface = ImGui::GetWindowDrawList();
    const int surfaceTone = data.onboarded ? surface->VtxBuffer.Size : -1;
    if (data.onboarded) {
        surface->PushClipRectFullScreen();
        surface->AddRectFilled(content.pos, ImVec2(content.pos.x + 1, content.pos.y + content.size.y), ImGui::GetColorU32(colors.mantle));
        surface->AddRectFilled(ImVec2(display.x - 1, content.pos.y), ImVec2(display.x, content.pos.y + content.size.y), ImGui::GetColorU32(colors.mantle));
        surface->PopClipRect();
    }
    const int surfaceRightTone = surfaceTone >= 0 ? surfaceTone + 4 : -1;
    if (!data.onboarded) {
        onboarding();
    } else {
        const bool list = !narrow || sidebarOpen || current < 0;
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - kPanelTopShift);
        crumb.on = false;
        bool resized = false; // a panel was dragged to a new size: saved when let go
        float dividerX = 0, dividerTop = 0, dividerBottom = 0; // the sidebar's right edge, top and bottom: the line goes on past both
        float sidebarEdge = 0; // where the sidebar ends (0 = none)
        float filesX = 0, filesTop = 0, filesBottom = 0; // the files panel's left edge, top and bottom (0 = not shown)
        const imshell::ResizableOptions lines{.line = ImGui::GetColorU32(themeColors().surface1),
                                              .lit = ImGui::GetColorU32(themeColors().surface1)};
        // the thread: the chat (the terminal under it) and the files beside it, or the files
        // alone where there is no room for both
        const auto threadArea = [&] {
            if (current < 0) {
                if (ui::EmptyState(data.projects.empty() ? "No project yet" : "No thread open",
                                   data.projects.empty() ? "Add a folder on this machine, or on another one over ssh."
                                                         : "Start a thread in one of your projects.",
                                   data.projects.empty() ? "Add project" : "New thread")) {
                    newThread(project);
                }
                if (data.projects.empty()) {
                    // the other ways to the same place, centred under the button
                    const std::string mod = ImGui::GetIO().ConfigMacOSXBehaviors ? "Cmd" : "Ctrl";
                    const std::string hints[] = {std::string(icon::label(icon::folder_plus(), "  The folder button, top left").c_str()),
                                                 std::string(icon::label(icon::keyboard(), "  ").c_str()) + mod + "+Shift+P, then Add project",
                                                 std::string(icon::label(icon::server(), "  Pick a host there for a folder over ssh").c_str())};
                    ImGui::Dummy(ImVec2(0, Theme::Spacing::L));
                    const float width = ImGui::GetContentRegionAvail().x;
                    for (const auto& hint : hints) {
                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (width - ImGui::CalcTextSize(hint.c_str()).x) / 2));
                        ImGui::TextColored(themeColors().overlay1, "%s", hint.c_str());
                    }
                }
                return;
            }
            Thread& t = *data.threads[current];
            const auto work = [&] {
                if (!terminalOpen) {
                    threadView(t);
                    return;
                }
                auto stacked = lines;
                stacked.axis = imshell::Axis::Vertical;
                if (imshell::BeginResizable("work", stacked)) {
                    if (imshell::ResizablePanel({.min = 160})) {
                        threadView(t);
                    }
                    if (imshell::ResizablePanel({.size = &terminalHeight, .min = 80})) {
                        terminalPanel(t);
                    }
                    resized |= imshell::EndResizable();
                }
                if (std::exchange(terminalExited, false)) {
                    closeTerminal(&t, "shell-exited"); // opening the panel again starts a new shell
                    terminalOpen = false;
                    focusInput = true;
                }
            };
            if (files.open && narrow) {
                resized |= filesPanel(t, false);
            } else if (files.open) {
                // the chat keeps 420 (its status line fits), the files 360
                if (imshell::BeginResizable("beside", lines)) {
                    if (imshell::ResizablePanel({.min = 420})) {
                        filesX = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 0.5f;
                        filesTop = ImGui::GetWindowPos().y;
                        filesBottom = filesTop + ImGui::GetWindowHeight();
                        work();
                    }
                    if (imshell::ResizablePanel({.size = &files.width, .min = 360})) {
                        resized |= filesPanel(t, true);
                    }
                    resized |= imshell::EndResizable();
                }
            } else {
                work();
            }
        };
        if (narrow) {
            // one at a time: the list over the thread
            if (list) {
                sidebarEdge = display.x;
                ImGui::PushStyleColor(ImGuiCol_ChildBg, colors.mantle);
                ImGui::BeginChild("sidebar", ImVec2(0, 0), ImGuiChildFlags_Borders);
                ImGui::PopStyleColor();
                sidebar();
                ImGui::EndChild();
            } else {
                ImGui::BeginChild("thread", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                threadArea();
                ImGui::EndChild();
            }
        } else if (data.sidebarHidden) {
            ImGui::BeginChild("thread", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            threadArea();
            ImGui::EndChild();
        } else if (imshell::BeginResizable("layout", lines)) {
            if (imshell::ResizablePanel({.size = &sidebarWidth, .min = 200, .fixed = true,
                                         .childFlags = ImGuiChildFlags_Borders})) {
                const double from = trace::nowMs();
                trace::Span s("ui.sidebar", "", 8);
                dividerX = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - 0.5f;
                sidebarEdge = dividerX + 0.5f;
                dividerTop = ImGui::GetWindowPos().y;
                dividerBottom = ImGui::GetWindowPos().y + ImGui::GetWindowHeight();
                sidebar();
                uiSidebarMs = trace::nowMs() - from;
            }
            if (imshell::ResizablePanel({.min = files.open ? 781.0f : 420.0f})) {
                const double from = trace::nowMs();
                trace::Span s("ui.thread-area", "", 8);
                threadArea();
                uiThreadMs = trace::nowMs() - from;
            }
            resized |= imshell::EndResizable();
        }
        // a divider: one line from the top edge to the bottom, over the piece imshell draws between the
        // panels (same pixel, same colour, lit the same), with its hit area along the whole length. one
        // for the sidebar's edge and one for the files panel's; dir is +1 when the panel grows to the right
        struct Splitter {
            bool grabbed = false; // a press on the line, until it is let go
            float from = 0, start = 0;
        };
        static Splitter splits[2];
        const float scale = std::max(1.0f, ImGui::GetIO().DisplayFramebufferScale.x);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const auto splitter = [&](int n, float edgeX, float top, float bottom, float& width, float dir, float lo, float hi) {
            Splitter& s = splits[n];
            const float edge = edgeX + 0.5f;
            const bool over = ImGui::IsMouseHoveringRect(ImVec2(edge - 4, 0), ImVec2(edge + 4, display.y), false);
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                s.grabbed = false;
            } else if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                s.grabbed = true;
            }
            const bool lit = s.grabbed || (over && !ImGui::IsMouseDown(ImGuiMouseButton_Left));
            ImDrawList* draw = ImGui::GetWindowDrawList();
            draw->PushClipRectFullScreen();
            const float at = std::floor(edge * scale) / scale;
            draw->AddRectFilled(ImVec2(at, 0), ImVec2(at + (lit ? 2.0f : 1.0f) / scale, display.y),
                                lit ? lines.lit : lines.line);
            draw->PopClipRect();
            // the ends beside the panels (the title bar, under the thread) are not imshell's handle
            const auto end = [&](const std::string& id, float from, float to) {
                if (to - from < 1) {
                    return;
                }
                ImGui::SetNextWindowPos(ImVec2(edge - 4, from));
                ImGui::SetNextWindowSize(ImVec2(8, to - from));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(0, 0));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
                ImGui::Begin(id.c_str(), nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                                                      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
                ImGui::InvisibleButton("##drag", ImVec2(8, to - from));
                if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
                if (ImGui::IsItemActivated()) {
                    s.from = mouse.x;
                    s.start = width;
                    s.grabbed = true;
                }
                if (ImGui::IsItemActive()) {
                    width = std::round(std::clamp(s.start + dir * (mouse.x - s.from), lo, std::max(lo, hi)));
                    imshell::requestFrames(std::chrono::milliseconds(100));
                }
                if (ImGui::IsItemDeactivated()) {
                    resized = true;
                }
                ImGui::End();
                ImGui::PopStyleVar(3);
            };
            end(std::format("##divider{}-top", n), 0, top);
            end(std::format("##divider{}-bottom", n), bottom, display.y);
        };
        if (!narrow && dividerX > 0) {
            splitter(0, dividerX, dividerTop, dividerBottom, sidebarWidth, 1, 200, display.x - (files.open ? 781.0f : 420.0f) - 1);
        }
        float filesEdge = display.x; // where the files panel's colour starts (nothing when it is closed)
        if (!narrow && files.open && filesX > 0) {
            filesEdge = filesX + 0.5f;
            splitter(1, filesX, filesTop, filesBottom, files.width, -1, 360, display.x - (data.sidebarHidden ? 0 : sidebarWidth) - 420.0f - 1);
        }
        // the panels' colours end where this frame's dividers are, not where last frame's were
        for (const auto [list, tone, rightTone] : {std::tuple{barList, barTone, barRightTone}, std::tuple{surface, surfaceTone, surfaceRightTone}}) {
            if (list && tone >= 0) {
                const float right = std::max(sidebarEdge, list->VtxBuffer[static_cast<size_t>(tone)].pos.x);
                list->VtxBuffer[static_cast<size_t>(tone) + 1].pos.x = right;
                list->VtxBuffer[static_cast<size_t>(tone) + 2].pos.x = right;
                const float left = std::min(filesEdge, display.x - 1);
                list->VtxBuffer[static_cast<size_t>(rightTone)].pos.x = left;
                list->VtxBuffer[static_cast<size_t>(rightTone) + 3].pos.x = left;
            }
        }
        if (resized) {
            save();
        }
        if (crumb.on) {
            // project / title on the bar's row over the conversation: drawn text, so a drag on it moves the window;
            // from the conversation's edge (after the buttons when they reach it) to short of the icons, the project
            // dropped first, then the title
            const float left = std::max(crumb.left, barLead);
            float right = std::min(crumb.right, bar.pos.x + bar.size.x - bar.rightInset - (3 * barButtonSize().x + 2 * 6 + 10) - 12);
            const float one = ImGui::CalcTextSize("0").x;
            // the note's room is kept whether it shows or not, so the title never moves when it comes and goes
            const float noteRoom = ImGui::CalcTextSize("Reconnecting...").x;
            if (right - noteRoom - 24 > crumb.left) {
                if (!crumb.note.empty()) {
                    const size_t n = static_cast<size_t>(noteRoom / one);
                    const std::string shown = crumb.note.size() > n ? cut(crumb.note, n - 2) + ".." : crumb.note;
                    barList->AddText(ImVec2(right - ImGui::CalcTextSize(shown.c_str()).x, bar.pos.y + (bar.size.y - ImGui::GetTextLineHeight()) * 0.5f),
                                     ImGui::GetColorU32(colors.overlay1), shown.c_str());
                }
                right -= noteRoom + 12;
            }
            const auto fit = [&](const std::string& text, float room) {
                const size_t n = static_cast<size_t>(std::max(0.0f, room / one));
                return text.size() > n ? (n > 2 ? cut(text, n - 2) + ".." : std::string()) : text;
            };
            const std::string head = crumb.project + " / ";
            std::string title = fit(crumb.title, right - left - head.size() * one);
            const bool both = title.size() >= std::min<size_t>(crumb.title.size(), 12);
            if (!both) {
                title = fit(crumb.title, right - left);
            }
            const float y = bar.pos.y + (bar.size.y - ImGui::GetTextLineHeight()) * 0.5f;
            float x = left;
            barList->PushClipRect(ImVec2(left, bar.pos.y), ImVec2(std::max(left, right), bar.pos.y + bar.size.y), true);
            if (both) {
                barList->AddText(ImVec2(x, y), ImGui::GetColorU32(colors.subtext0), crumb.project.c_str());
                x += ImGui::CalcTextSize(crumb.project.c_str()).x + ImGui::CalcTextSize(" ").x;
                barList->AddText(ImVec2(x, y), ImGui::GetColorU32(colors.overlay0), "/");
                x += ImGui::CalcTextSize("/ ").x;
            }
            barList->AddText(ImVec2(x, y), ImGui::GetColorU32(colors.text), title.c_str());
            barList->PopClipRect();
        }
    }
    // cmd/ctrl+shift+p: quick actions
    const ImGuiIO& io = ImGui::GetIO();
    if (trace::enabled() && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        const ImGuiWindow* over = ImGui::GetCurrentContext()->HoveredWindow;
        trace::event(ImGui::IsMouseClicked(ImGuiMouseButton_Left) ? "click" : "right-click",
                     std::format("{:.0f},{:.0f} in {}", io.MousePos.x, io.MousePos.y, over ? over->Name : "-"));
    }
    if (trace::enabled()) {
        // a splitter drag: which one, how far, and the cadence of the frames drawn meanwhile
        struct Drag {
            bool on = false;
            std::string name;
            ImVec2 from;
            float side = 0, tree = 0, worst = 0;
            int frames = 0;
        };
        static Drag drag;
        const ImGuiWindow* over = ImGui::GetCurrentContext()->HoveredWindow;
        const std::string hovered = over ? over->Name : "";
        if (!drag.on && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            (hovered.find("handle") != std::string::npos || hovered.find("divider") != std::string::npos)) {
            drag = {true, hovered, io.MousePos, sidebarWidth, files.treeWidth, 0, 0};
        }
        if (drag.on) {
            ++drag.frames;
            drag.worst = std::max(drag.worst, io.DeltaTime * 1000.0f);
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                trace::act("splitter-drag", std::format("{} moved={:.0f}px sidebar {:.0f}->{:.0f} tree {:.0f}->{:.0f} frames={} slowest={:.1f}ms",
                                                         drag.name, io.MousePos.x - drag.from.x, drag.side, sidebarWidth,
                                                         drag.tree, files.treeWidth, drag.frames, drag.worst));
                drag.on = false;
            }
        }
    }
    if (data.onboarded && (io.KeySuper || io.KeyCtrl) && io.KeyShift &&
        ImGui::IsKeyPressed(ImGuiKey_P, false)) {
        paletteOpen(true);
    }
    // ctrl+`: the terminal of the open thread
    if (data.onboarded && current >= 0 && (io.KeySuper || io.KeyCtrl) &&
        ImGui::IsKeyPressed(ImGuiKey_GraveAccent, false)) {
        toggleTerminal();
    }
    // ctrl+b: the files of the open thread
    if (data.onboarded && current >= 0 && (io.KeySuper || io.KeyCtrl) &&
        ImGui::IsKeyPressed(ImGuiKey_B, false)) {
        files.open = !files.open;
    }
    // ui checks: IMCODE_DEV="new;palette;actions;models;import;addmachine;send:<text>" (any of them), each once
    if (const char* dev = std::getenv("IMCODE_DEV"); dev) {
        static int frames = 0;
        ++frames;
        const std::string all = std::string(";") + dev + ";";
        if (frames == 5 && (all.find(";new;") != std::string::npos)) {
            newThread(project);
        }
        // ;link:<host>=<state>:<reason>; says where a machine stands (ui checks of the machine list)
        for (size_t at = all.find(";link:"); frames == 5 && at != std::string::npos; at = all.find(";link:", at + 1)) {
            const std::string spec = all.substr(at + 6, all.find(';', at + 1) - at - 6);
            const auto eq = spec.find('='), colon = spec.find(':', eq);
            if (eq != std::string::npos) {
                setHostLink(spec.substr(0, eq), spec.substr(eq + 1, colon - eq - 1).c_str(), colon == std::string::npos ? "" : spec.substr(colon + 1));
            }
        }
        if (frames == 40 && ((all.find(";palette;") != std::string::npos) || (all.find(";actions;") != std::string::npos))) {
            paletteOpen((all.find(";actions;") != std::string::npos));
        }
        if (const auto at = all.find(";send:"); frames == 40 && at != std::string::npos && current >= 0) {
            data.threads[current]->send(all.substr(at + 6, all.find(';', at + 1) - at - 6),
                                        std::exchange(attachments, {}));
        }
        for (int rep = 0, reps = all.find(";long;") != std::string::npos ? 25 : 1; frames == 40 && rep < reps && (all.find(";wide;") != std::string::npos || reps > 1) && current >= 0; ++rep) {
            // things that are wider than a panel: a code line, a table, a url, one long word, a tool card
            Thread& t = *data.threads[current];
            Item user;
            user.kind = Item::Kind::User;
            user.text = "show me the wide things";
            t.items.push_back(user);
            Item reply;
            reply.kind = Item::Kind::Assistant;
            reply.text = "A long url: https://example.com/a/very/long/path/that/never/breaks/and/keeps/going/on/and/on/and/on/forever/and/ever/index.html?query=1&other=2&more=3\n\n" +
                         std::string(240, 'z') + "\n\n```cpp\nconst auto line = \"" + std::string(260, 'c') +
                         "\";\n```\n\n| name | description | path | owner | notes | more | and more |\n|---|---|---|---|---|---|---|\n| " +
                         std::string(60, 'a') + " | " + std::string(60, 'b') + " | " + std::string(60, 'c') + " | " +
                         std::string(60, 'd') + " | x | y | z |\n\n`" + std::string(240, 'i') + "`\n";
            t.items.push_back(reply);
            Item tool;
            tool.kind = Item::Kind::Tool;
            tool.toolId = "t1";
            tool.toolTitle = "Read /Users/someone/projects/a/very/long/path/that/goes/on/and/on/and/on/and/on/and/on/and/on/file.cpp";
            tool.toolStatus = "completed";
            tool.toolOutput = std::string(300, 'o');
            t.items.push_back(tool);
        }
        devOpenModels = frames == 40 && (all.find(";models;") != std::string::npos);
        if (const auto at = all.find(";remote:"); frames == 40 && at != std::string::npos) {
            paletteOpen();
            palette.step = Palette::Step::Host;
            palette.host = all.substr(at + 8, all.find(';', at + 1) - at - 8);
            paletteGo(palette.host, "");
        }
        if (frames == 40 && all.find(";installing;") != std::string::npos) {
            installing = "cursor"; // the row's progress, without a download
        }
        if (frames == 39 && all.find(";worktree;") != std::string::npos && current >= 0) {
            data.threads[current]->wantWorktree = true;
        }
        if (const auto at = all.find(";attach:"); frames == 39 && at != std::string::npos) {
            attachments.push_back(all.substr(at + 8, all.find(';', at + 1) - at - 8));
        }
        if (frames == 40 && all.find(";import;") != std::string::npos) {
            hostImport.host = "opc@129.150.46.134";
            hostImport.found = {{"claude-code", "/srv/app", "s1", "fix the bug", 1}, {"codex", "/srv/api", "s2", "hello", 2}};
            hostImport.wantOpen = true;
        }
        if (frames == 40 && all.find(";addmachine;") != std::string::npos) {
            machineAdding = machineFocus = true;
        }
        if (frames == 40 && all.find(";settings;") != std::string::npos) {
            settingsWant = true;
        }
        // ;mode:<value>; sets the open thread's permission mode once the agent offers modes
        if (const auto at = all.find(";mode:"); at != std::string::npos && current >= 0 && !devModeSet) {
            Thread& t = *data.threads[current];
            for (const auto& option : t.config) {
                if (option.category == "mode") {
                    t.setConfig(option.id, all.substr(at + 6, all.find(';', at + 1) - at - 6));
                    devModeSet = true;
                }
            }
        }
        if (frames == 40 && all.find(";graph;") != std::string::npos && current >= 0) {
            graphOpen(*data.threads[current]);
        }
        if (frames == 120 && all.find(";log;") != std::string::npos && current >= 0) {
            logOpen(*data.threads[current]);
        }
        if (frames == 40 && all.find(";changes;") != std::string::npos && current >= 0) {
            dockOpen(*data.threads[current]);
        }
        if (frames == 40 && all.find(";hosts;") != std::string::npos) {
            paletteOpen();
            palette.step = Palette::Step::Host;
        }
        // one of each kind of transcript item
        if (frames == 40 && all.find(";demo;") != std::string::npos && current >= 0) {
            Thread& t = *data.threads[current];
            t.title = "Rename the config loader";
            t.items.push_back({.kind = Item::Kind::User, .text = "Rename the config loader and update its callers."});
            t.items.push_back({.kind = Item::Kind::Thought, .text = "The loader is used in three files; the tests name it too."});
            Item plan{.kind = Item::Kind::Plan};
            plan.plan = {{"Find the callers", "high", "completed", {}},
                         {"Rename the function", "medium", "in_progress", {}},
                         {"Run the tests", "medium", "pending", {}}};
            t.items.push_back(plan);
            t.items.push_back({.kind = Item::Kind::Tool, .toolId = "1", .toolTitle = "Bash grep -rn loadConfig src /private/tmp/claude-501/-Users-dunkbing-code-dunkbing-t3cpp/8eee8e67-f825-496c-a55d-f9af24913174/scratchpad/a-long-folder/and-more",
                               .toolStatus = "completed", .toolOutput = "src/a.cpp:12\nsrc/b.cpp:40"});
            // what the turn changed (trees made up: the dialog shows nothing for them)
            t.items.push_back({.kind = Item::Kind::TurnChanges, .filesChanged = 3, .linesAdded = 24, .linesRemoved = 9});
            // a run of reads: folded into one line
            for (const char* file : {"Read src/a.cpp", "Read src/b.cpp", "Read src/config.hpp", "ls src"}) {
                t.items.push_back({.kind = Item::Kind::Tool, .toolId = file, .toolTitle = file,
                                   .toolStatus = "completed"});
            }
            Item edit{.kind = Item::Kind::Tool, .toolId = "2", .toolTitle = "Edit src/config.cpp",
                      .toolStatus = "completed"};
            const std::string before = "#include \"config.hpp\"\n\n// reads the file\nConfig loadConfig(const std::string& path) {\n"
                                       "    Config out;\n    out.path = path;\n    return out;\n}\n";
            const std::string after = "#include \"config.hpp\"\n\n// reads the file, or the defaults when it is missing\n"
                                      "Config readConfig(const std::string& path) {\n    Config out;\n    out.path = path;\n"
                                      "    out.retries = 3;\n    return out;\n}\n";
            edit.changes.push_back({"src/store.cpp", Diff::lines(before, after), 3, 2});
            edit.toolPath = "src/store.cpp";
            t.items.push_back(edit);
            Item ask{.kind = Item::Kind::Permission};
            ask.permission.title = "Run `ctest --test-dir build`";
            ask.permission.options = {{"a", "Allow once", "allow_once", {}},
                                      {"b", "Always allow", "allow_always", {}},
                                      {"c", "Reject", "reject_once", {}}};
            t.items.push_back(ask);
            t.items.push_back({.kind = Item::Kind::Assistant, .text = "Renamed `loadConfig` to `readConfig` in **3 files**.\n\n```cpp\n"
                                        "// was loadConfig\nConfig readConfig(const std::string& path);\n"
                                        "const int retries = 3;\n```"});
            Item auth{.kind = Item::Kind::Auth};
            auth.authMethods.resize(2);
            auth.authMethods[0].name = "Log in with your account";
            auth.authMethods[0].type = "terminal";
            auth.authMethods[0].args = {"--login"};
            auth.authMethods[1].name = "Use an API key";
            t.items.push_back(auth);
            t.items.push_back({.kind = Item::Kind::Info, .text = "Turn stopped: max_tokens"});
            t.items.push_back({.kind = Item::Kind::Error, .text = "The agent exited: connection reset"});
        }
        if (frames == 40 && all.find(";browse;") != std::string::npos) {
            paletteOpen();
            paletteGo("", data.projects.empty() ? "" : data.projects.front().cwd);
        }
        if (frames == 40 && all.find(";term;") != std::string::npos) {
            toggleTerminal();
        }
        if (frames == 40 && all.find(";files;") != std::string::npos) {
            files.open = !files.open;
        }
        if (const auto at = all.find(";file:"); frames == 40 && at != std::string::npos) {
            showFile(all.substr(at + 6, all.find(';', at + 1) - at - 6));
        }
        // later: the panel's first frame starts with an empty filter
        if (const auto at = all.find(";filter:"); frames == 45 && at != std::string::npos) {
            std::snprintf(files.filter, sizeof(files.filter), "%s",
                          all.substr(at + 8, all.find(';', at + 1) - at - 8).c_str());
        }
        imshell::requestFrames();
    }
    // a sign-in the open thread wants run: in its terminal, opened for it
    if (current >= 0 && !data.threads[current]->terminalCommand.empty()) {
        Thread& t = *data.threads[current];
        t.signInCommand = std::exchange(t.terminalCommand, {});
        // the shell prints the exit code when the sign-in ends: the window reads it and goes on by itself
        terminalRun = t.signInCommand + "; printf 'imcode-signin-exit:%s\\n' $?";
        t.signInWatch = true;
        t.signInExit = 0;
        terminalOpen = true;
        focusTerminal = true;
    }
    paletteDraw();
    machineDialog(false);
    handleDrops();
    dropIndicator();
    importDialog();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Comma)) { // cmd+, on mac
        settingsWant = true;
    }
    settingsDraw();
    graphDraw();
    logDraw();
    changesDraw(changes, false);
    if (switchProjectTo >= 0) {
        newThread(std::exchange(switchProjectTo, -1));
    }
    ImGui::End();
    // linux finds updates quietly (macos and windows prompt by themselves): say so once
    static bool updateTold = false;
    if (!updateTold && imshell::updater::Available()) {
        updateTold = true;
        ui::Toast(("ImCode " + imshell::updater::LatestVersion() + " is available: Settings to update").c_str(), ui::Tone::Info, 8);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false)) {
        // where every Enter went, sent or not: the window that has the key, and what could be eating it
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        trace::event("key.enter", std::format("active={} nav={} wantText={} popup={} imeBox={} ctrl={} shift={} alt={} super={}",
                                              g.ActiveIdWindow ? g.ActiveIdWindow->Name : "-", g.NavWindow ? g.NavWindow->Name : "-",
                                              ImGui::GetIO().WantTextInput, ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId),
                                              g.PlatformImeData.WantVisible, ImGui::GetIO().KeyCtrl, ImGui::GetIO().KeyShift,
                                              ImGui::GetIO().KeyAlt, ImGui::GetIO().KeySuper));
    }
    static bool displayNoted = false;
    if (!displayNoted) { // the screen and where the thread in front runs: known once there is a frame
        displayNoted = true;
        const ImGuiIO& io0 = ImGui::GetIO();
        trace::env(std::format("display={:.0f}x{:.0f} scale={:.1f} thread-host={}", io0.DisplaySize.x, io0.DisplaySize.y,
                               io0.DisplayFramebufferScale.x,
                               current < 0 ? "-" : data.threads[current]->host.empty() ? "local" : data.threads[current]->host));
    }
    {
        // what ImGui believes is held while a text field has the keyboard, logged when it changes: a modifier or
        // Enter that never came up shows here (the os's own state is not what ImGui keeps)
        static std::string heldBefore;
        const ImGuiIO& keys = ImGui::GetIO();
        const std::string held = std::format("ctrl={} shift={} alt={} super={} enter={}", keys.KeyCtrl, keys.KeyShift,
                                             keys.KeyAlt, keys.KeySuper, ImGui::IsKeyDown(ImGuiKey_Enter));
        if (keys.WantTextInput && held != heldBefore) {
            trace::event("key.state", held);
        }
        heldBefore = held;
    }
    transferCard();
    ui::RenderToasts();
    imshell::Alert::render(); // last: over everything
    traceState();
    if (trace::nowMs() - frameFrom > 100) { // a stall the user can feel: say where the time went
        frameSpan.note(std::format("sidebar={:.0f}ms thread-area={:.0f}ms", uiSidebarMs, uiThreadMs));
    }
    uiSidebarMs = uiThreadMs = 0;
    traceResize(frameFrom, crumb.on ? crumb.right - crumb.left : -1.0f);
}

#if TARGET_OS_IPHONE
// ios: uikit owns the loop and the process start (src/ios_main.mm); its root controller creates the shell here
bool imcodeCreateShell() {
    static imshell::App shell;
    static App app;
    imshell::Config config;
    config.title = "ImCode";
    config.appName = "imcode";
    app.shell = &shell;
    app.upload = [](const uint8_t* rgba, int w, int h) { return shell.createTexture(rgba, w, h); };
    return shell.create(config, app);
}
#else
int main(int argc, char** argv) {
#if !TARGET_OS_IPHONE
    // a core without a window, or the relay to one (docs/core.md)
    if (argc > 1 && (std::string_view(argv[1]) == "--core" || std::string_view(argv[1]) == "--connect" || std::string_view(argv[1]) == "--stop")) {
        const char* dataDir = std::getenv("IMCODE_DATA_DIR");
        const std::filesystem::path dir = dataDir ? dataDir : imshell::DataDir("imcode");
        const std::string_view mode = argv[1];
#if defined(__APPLE__) || defined(_WIN32)
        if (mode == "--core") {
            const EmbeddedImage* tray = findEmbeddedImage("tray");
            return CoreDock::run(dir, tray ? tray->data : nullptr, tray ? tray->size : 0); // the core with a menu-bar item
        }
#endif
        return mode == "--core" ? CoreServer::run(dir) : mode == "--stop" ? CoreServer::stop(dir) : CoreServer::connect(dir);
    }
#endif
    imshell::Config config;
    config.title = "ImCode";
    config.appName = "imcode";
    config.titleBar = true;
    config.titleBarHeight = barHeight;
    if (const EmbeddedImage* icon = findEmbeddedImage("imcode-256")) { // the Dock and window icon, also outside a bundle
        config.icon = {icon->data, icon->size};
    }
    // the size and place it was left at (not with IMCODE_WINDOW, which the ui checks use)
    std::vector<int> restore;
    if (!std::getenv("IMCODE_WINDOW") && !std::getenv("IMCODE_SHOT")) {
        const char* dataDir = std::getenv("IMCODE_DATA_DIR");
        restore = Store::loadWindow(std::filesystem::path(dataDir ? dataDir : imshell::DataDir("imcode")));
        if (restore.size() == 4 && restore[0] >= 400 && restore[1] >= 300) {
            config.width = restore[0], config.height = restore[1];
        } else {
            restore.clear();
        }
    }
    // IMCODE_WINDOW=<width>x<height>: the first window size (ui checks of narrow layouts)
    if (const char* size = std::getenv("IMCODE_WINDOW")) {
        std::sscanf(size, "%dx%d", &config.width, &config.height);
    }
    static App app;
    // imcode <folder>: that folder as a project, with a new thread
    // anything else is ignored: the system passes arguments of its own on some launches
    for (int i = 1; i < argc; ++i) {
        if (std::error_code ec; app.openFolder.empty() && std::filesystem::is_directory(argv[i], ec)) {
            app.openFolder = std::filesystem::canonical(argv[i], ec).string();
        }
    }
    // IMCODE_SHOT=<file.ppm>: no window; the ui after IMCODE_SHOT_FRAMES frames (240) as a picture
    if (const char* shot = std::getenv("IMCODE_SHOT")) {
        const char* frames = std::getenv("IMCODE_SHOT_FRAMES");
        const int code = runHeadless(app, shot, config.width, config.height, frames ? std::atoi(frames) : 240);
        app.stopHost();
        app.endCoreIfNotKept();
        app.terminals.clear();
        app.data.threads.clear();
        AcpHost::setWake(nullptr);
        return code;
    }
    // not imshell::Run: markdown and icon textures are freed between run() and destroy()
    static imshell::App shell;
    app.shell = &shell;
    app.upload = [](const uint8_t* rgba, int w, int h) { return shell.createTexture(rgba, w, h); };
    if (!shell.create(config, app)) {
        return 1;
    }
#if defined(__APPLE__) || defined(_WIN32) // shortcut: the window place is not kept on linux (gtk shell), add it there when imshell exposes it
    restoreWindow(shell.glfwWindow(), restore);
#endif
    // a click on a "finished" notification opens its thread (set before the loop: a click that
    // launched the app waits for it)
    imshell::notifications::OnPress([](const std::string& id) {
        app.pressedSession = id;
        imshell::ShowWindow();
        imshell::requestFrames();
    });
    // empty feeds (a dev build) leave it off
    imshell::updater::Start({.appName = "ImCode", .version = IMCODE_VERSION, .appcastUrl = IMCODE_APPCAST_URL,
                             .publicKey = IMCODE_UPDATE_KEY, .manifestUrl = IMCODE_MANIFEST_URL});
    shell.run();
    imshell::updater::Stop();
    app.icons.clear();
    imshell::Markdown::Shutdown();
    // stop the shells and the agents while the loop they wake still exists, not during static teardown
    app.stopHost();
    app.endCoreIfNotKept();
    if (!app.terminals.empty()) {
        trace::event("terminal.close", std::format("count={} reason=quit", app.terminals.size()));
    }
    app.terminals.clear();
    app.data.threads.clear();
    AcpHost::setWake(nullptr);
    shell.destroy();
    return 0;
}
#endif

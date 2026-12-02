#include "tip.hpp"
#include "app.hpp"

#include "imshell/button.hpp"
#include "imshell/components.hpp"
#include "imshell/embedded.hpp"
#include "imshell/file_dialog.hpp"
#include "home.hpp"
#include "imshell/image.hpp"
#include "imshell/resizable.hpp"
#include "imshell/toggle_button.hpp"
#include "colors.hpp"
#include "imshell/updater.hpp"
#include "trace.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include "platform.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif

using Theme = imshell::Theme;
namespace ui = imshell::ui;

namespace {
    // a section: its name in the left column, the rows to the right of it
    // (a narrow window stacks them: the name above its rows)
    void beginSection(const char* name, bool narrow) {
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        ImGui::TextColored(themeColors().subtext0, "%s", name);
        if (!narrow) {
            ImGui::SameLine(140);
        }
        ImGui::BeginGroup();
    }
    void endSection() {
        ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
    }
    // the next item ends at the right edge of the column
    void alignRight(float itemWidth) {
        ImGui::SameLine(); // then by cursor: SameLine's own offset counts from the group
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - itemWidth);
    }
    void wrapped(const ImVec4& color, const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
} // namespace

void App::installAgent(const AcpAgentDef& def) {
    if (registry.isBusy()) {
        return;
    }
    installing = def.id;
    if (!def.npmPackage.empty()) {
        registry.startInstallBun(); // npm agents run on the managed bun
    } else {
        registry.startFetch(); // then its binary, once the registry is here
    }
}

void App::pollInstall() {
    if (installing.empty() || !registry.poll()) {
        return;
    }
    const AcpAgentDef* def = AcpAgents::find(installing);
    if (!registry.error().empty()) {
        ui::Toast(registry.error().c_str(), ui::Tone::Danger, 6);
        installing.clear();
        return;
    }
    // the registry list arrived: now the binary itself
    if (def && def->npmPackage.empty() && registry.installedName().empty()) {
        if (const AcpRegistryAgent* agent = registry.find(def->registryId)) {
            registry.startInstall(*agent);
            return;
        }
        ui::Toast((def->name + " has no download for this machine").c_str(), ui::Tone::Danger, 6);
        installing.clear();
        return;
    }
    if (!agentOn(installing)) {
        data.agents.push_back(installing);
        save();
    }
    installing.clear();
    startScan(); // it is launchable now
}

// each agent: its mark and name, then ready / turn on or off / install
void App::agentRows(bool narrow) {
    const Colors colors = themeColors();
    if (!scanned) {
        ui::Progress(-1, "Looking for agents");
    }
    const auto& catalog = AcpAgents::catalog();
    for (size_t i = 0; scanned && i < catalog.size(); ++i) {
        const AcpAgentDef& def = catalog[i];
        ImGui::PushID(static_cast<int>(i));
        agentIcon(def.id, 16, ImGui::GetFrameHeight());
        ImGui::SameLine(0, 10);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(def.name.c_str());
        const bool on = agentOn(def.id);
        if (installing == def.id) {
            // on the row, where the button was: the bar in the middle of the row's height
            alignRight(90 + 90);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(colors.subtext0, "Installing");
            alignRight(90);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetFrameHeight() * 0.5f - 3);
            ui::Progress(-1, nullptr, 90);
        } else if (!scan.ready[i]) {
            alignRight(90);
            if (imshell::Button("Install", imshell::ButtonVariant::Secondary, ImVec2(90, 0))) {
                installAgent(def);
            }
        } else {
            if (on) {
                alignRight(narrow ? 90 + 28 : 90 + 80);
                ImGui::TextColored(colors.green, "%s", (narrow ? std::string(icon::check()) : icon::label(icon::check(), " Ready")).c_str());
            }
            alignRight(90);
            if (imshell::Button(on ? "Turn off" : "Turn on", imshell::ButtonVariant::Secondary,
                               ImVec2(90, 0))) {
                if (on) {
                    std::erase(data.agents, def.id);
                } else {
                    data.agents.push_back(def.id);
                }
                save();
            }
        }
        ImGui::PopID();
    }
}

namespace {
    // this computer's name, as the network knows it
    std::string computerName() {
        char name[256] = "this machine";
#ifdef _WIN32
        if (const char* env = std::getenv("COMPUTERNAME")) {
            std::snprintf(name, sizeof(name), "%s", env);
        }
#else
        gethostname(name, sizeof(name));
#endif
        if (char* dot = std::strchr(name, '.')) {
            *dot = 0; // "name.local"
        }
        return name;
    }
} // namespace

// true while the dialog is up. it is drawn twice a frame, once inside the settings and once
// outside: a popup opens at the nesting level it was asked for at, and only that call finds it
bool App::machineDialog(bool inSettings) {
    const Colors colors = themeColors();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // adding a machine: a dialog of its own, drawn where it was asked for (over the settings, or over the app)
    static std::vector<SSHHostEntry> configured; // ~/.ssh/config, read when the dialog opens
    if (std::exchange(inSettings ? machineAddingIn : machineAdding, false)) {
        trace::act("add-machine", inSettings ? "from settings" : "from the app");
        const char* config = std::getenv("IMCODE_SSH_CONFIG");
        configured = parseSSHConfig(config ? config : "");
        ImGui::OpenPopup("##addMachine");
    }
    // a machine is saved only once ssh reached it; an answer for a dialog closed meanwhile is dropped
    machineOp.check([&](MachineTry r) {
        setHostLink(r.host, r.ok ? "connected" : "failed", r.ok ? "" : r.error.message);
        if (r.host != machineTrying) {
            return;
        }
        if (r.ok) {
            if (std::ranges::find(data.machines, r.host) == data.machines.end()) {
                data.machines.push_back(r.host);
            }
            save();
            machineTrying.clear();
            offerImport(r.host);
            machineScanning = hostImport.op.isRunning();
            machineDone = !machineScanning;
        } else {
            machineError = r.error.message;
            machineAskSecret = r.error.needsSecret;
            if (machineAskSecret) {
                machineSecret.clear();
                machineFocus = true;
            }
        }
    });
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, vp->WorkSize.x - 32), 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 18));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool adding = ImGui::BeginPopupModal("##addMachine", nullptr,
                                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (adding) {
        const bool sheetOpen = keySheet || keysSheet; // their own escape and clicks must not close this dialog
        const bool done = std::exchange(machineDone, false) || (machineScanning && !hostImport.op.isRunning());
        if (done) {
            machineScanning = false;
        }
        const auto known = [&](const std::string& host) {
            return std::ranges::find(data.machines, host) != data.machines.end() ||
                   std::ranges::any_of(data.projects, [&](const Store::Project& p) { return p.host == host; });
        };
        const bool connecting = machineOp.isRunning();
        const bool busy = connecting || machineScanning;
        // connects first; the answer is handled above, next frame
        const auto add = [&](const std::string& typed, const std::string& host) {
            // words are only for a pasted ssh command: anything else with a space is not a target
            const bool spaced = typed.find_first_of(" \t") != std::string::npos;
            if (connecting) {
                return;
            }
            if (host.empty() || (spaced && !typed.starts_with("ssh "))) {
                machineError = "bad ssh target \"" + typed + "\"";
            } else if (known(host) && !machineAskSecret) {
                machineError = host + " is already there";
            } else {
                machineError.clear();
                if (TARGET_OS_IPHONE) {
                    Ssh::setHostKey(host, machineKey);
                    Ssh::rememberPassphrases(machineRemember);
                }
                machineTrying = host;
                setHostLink(host, "connecting");
                machineOp.start([host, secret = machineSecret] {
                    MachineTry out{.host = host};
                    out.ok = Ssh::session(host, secret, out.error) != nullptr;
                    return out;
                });
            }
        };
        ImGui::PushFont(nullptr, 18.0f);
        ImGui::TextUnformatted("Add a machine");
        ImGui::PopFont();
        ImGui::SameLine();
        const float closeSize = ImGui::GetFrameHeight();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - closeSize);
        const bool closeX = imshell::IconButton(icon::xmark(), imshell::ButtonVariant::Secondary, ImVec2(closeSize, closeSize));
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        ImGui::TextWrapped(TARGET_OS_IPHONE ? "A server, a Mac mini, a box at home. ImCode reaches it over ssh."
                                            : "A VPS, a Mac mini, a box at home: ImCode reaches it over ssh, and agents there keep running while your laptop sleeps.");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        const float addWidth = 64;
        // every region keeps its size whatever happens (the config list scrolls, the password row and
        // the status slot are always laid out), so the dialog never grows or moves
        const bool listed = !TARGET_OS_IPHONE; // phones have no ssh config
        if (listed) {
            ImGui::TextColored(colors.overlay1, "From your ssh config");
            ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
            const float rowStep = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;
            ImGui::BeginChild("##configured", ImVec2(0, rowStep * 3), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        }
        bool header = false;
        for (const SSHHostEntry& entry : configured) {
            if (!listed || known(entry.alias)) {
                continue;
            }
            header = true;
            ImGui::PushID(entry.alias.c_str());
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(colors.overlay1, "%s", icon::server());
            ImGui::SameLine(0, 12);
            ImGui::TextUnformatted(entry.alias.c_str());
            if (!entry.hostname.empty()) {
                ImGui::SameLine(0, 10);
                ImGui::TextColored(colors.overlay0, "%s", (entry.user.empty() ? entry.hostname : entry.user + "@" + entry.hostname).c_str());
            }
            ImGui::SameLine(ImGui::GetContentRegionMax().x - addWidth);
            ImGui::BeginDisabled(busy);
            if (imshell::Button(connecting && machineTrying == entry.alias ? "..." : "Add", imshell::ButtonVariant::Secondary,
                                ImVec2(addWidth, 0))) {
                std::snprintf(machineInput, sizeof(machineInput), "%s", entry.alias.c_str());
                add(entry.alias, entry.alias);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        if (listed) {
            if (!header) {
                ImGui::TextColored(colors.overlay0, "Nothing else in your ssh config.");
            }
            ImGui::EndChild();
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        ImGui::TextColored(colors.overlay1, listed ? "Or type how ssh reaches it" : "Type how ssh reaches it");
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        if (std::exchange(machineFocus, false)) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - addWidth - 8);
        bool enter = ImGui::InputTextWithHint("##typed", "user@host, or ssh user@host", machineInput, sizeof(machineInput),
                                              ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0, 8);
        ImGui::BeginDisabled(busy);
        enter |= imshell::Button("Add##typed", imshell::ButtonVariant::Primary, ImVec2(addWidth, 0));
        ImGui::EndDisabled();
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        if (machineAskSecret) {
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - addWidth - 8);
            if (std::exchange(machineFocus, false)) {
                ImGui::SetKeyboardFocusHere();
            }
            enter |= ui::TextField("Password or key passphrase", machineSecret,
                                   {.password = true, .flags = ImGuiInputTextFlags_EnterReturnsTrue});
        } else {
            ImGui::Dummy(ImVec2(0, ImGui::GetFrameHeight())); // the row is reserved
        }
        if (TARGET_OS_IPHONE) { // phones have no ~/.ssh: keys come from the files app or the clipboard
            if (std::exchange(machineKeysStale, false)) {
                machineKeys = Ssh::keyNames();
                machinePublic.clear();
                for (const std::string& key : machineKeys) {
                    if (std::string pub = Ssh::publicKey(key); !pub.empty()) {
                        machinePublic[key] = std::move(pub);
                    }
                }
                if (std::ranges::find(machineKeys, machineKey) == machineKeys.end()) {
                    machineKey.clear();
                }
            }
            // one row that opens the keys sheet
            ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
            const float rowHeight = ImGui::GetFrameHeight() + 8;
            const ImVec2 rowAt = ImGui::GetCursorScreenPos();
            const float rowWidth = ImGui::GetContentRegionAvail().x;
            if (ImGui::Selectable("##keysRow", false, ImGuiSelectableFlags_NoAutoClosePopups, ImVec2(rowWidth, rowHeight))) {
                keysSheet = true;
                ImGui::OpenPopup("##keysSheet");
            }
            const std::string summary = (machineKeys.empty() ? std::string("None yet")
                                         : !machineKey.empty() ? machineKey
                                                               : std::to_string(machineKeys.size()) + (machineKeys.size() == 1 ? " key" : " keys")) +
                                        "  >";
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const float textY = rowAt.y + (rowHeight - ImGui::GetTextLineHeight()) / 2;
            draw->AddText(ImVec2(rowAt.x + 4, textY), ImGui::ColorConvertFloat4ToU32(colors.text), icon::label(icon::key(), "   Keys").c_str());
            draw->AddText(ImVec2(rowAt.x + rowWidth - ImGui::CalcTextSize(summary.c_str()).x - 4, textY),
                          ImGui::ColorConvertFloat4ToU32(colors.overlay1), summary.c_str());
            keysSheetDraw();
        }
        if (std::exchange(machineRetry, false)) {
            enter = true;
        }
        if (enter) {
            add(machineInput, Ssh::destination(machineInput));
        }
        // the status slot: two lines, always laid out; a longer message is cut and shown whole on hover
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        ImGui::BeginChild("##status", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 2), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (busy) {
            ui::Progress(-1, (connecting ? "Connecting to " + machineTrying : "Looking for earlier sessions on " + hostImport.host).c_str());
        } else if (!machineError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, machineAskSecret ? colors.yellow : colors.red);
            ImGui::TextWrapped("%s", machineError.c_str());
            ImGui::PopStyleColor();
            if (ImGui::IsWindowHovered()) {
                ImGui::SetTooltip("%s", machineError.c_str());
            }
        }
        ImGui::EndChild();
        if (done || (closeX && !sheetOpen) || (!sheetOpen && (ImGui::IsKeyPressed(ImGuiKey_Escape) ||
            (ImGui::IsMouseClicked(0) && !ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows |
                                                                 ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))))) {
            if (!done) {
                machineTrying.clear(); // abandoned: a late answer is dropped
                machineScanning = false;
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    return adding;
}

// the keys of this phone: import, paste or generate one, pick the one for this machine
// the keys of this phone: import, paste or generate one, pick the one for this machine
void App::keysSheetDraw() {
    const Colors colors = themeColors();
    const bool nested = keySheet; // the generate sheet's own escape must not close this one too
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, vp->WorkSize.x - 16), 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool open = ImGui::BeginPopupModal("##keysSheet", nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (!open) {
        keysSheet = false;
        return;
    }
    const float x0 = ImGui::GetCursorPosX();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Keys");
    ImGui::SameLine(x0 + width - 64);
    const bool done = imshell::Button("Done", imshell::ButtonVariant::Primary, ImVec2(64, 0));
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    if (machineKeys.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        ImGui::TextWrapped("No keys yet. Add one to sign in without a password.");
        ImGui::PopStyleColor();
    }
    for (const std::string& key : machineKeys) {
        ImGui::PushID(key.c_str());
        const bool chosen = machineKey == key;
        const bool hasPublic = machinePublic.contains(key);
        const float h = ImGui::GetFrameHeight();
        const float buttons = h + 8 + (hasPublic ? h + 8 : 0);
        // a checkbox and the name, both one tap target: the ticked key is the only one used for this machine, none ticked tries them all
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##pick", ImVec2(ImGui::GetContentRegionAvail().x - buttons, h))) {
            machineKey = chosen ? "" : key;
        }
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const float box = 22;
        const ImVec2 min(at.x + 2, at.y + (h - box) * 0.5f);
        draw->AddRectFilled(min, ImVec2(min.x + box, min.y + box), ImGui::GetColorU32(chosen ? colors.blue : colors.surface0), 6);
        if (!chosen) {
            draw->AddRect(min, ImVec2(min.x + box, min.y + box), ImGui::GetColorU32(colors.overlay0), 6);
        } else {
            const ImVec2 mark = ImGui::CalcTextSize(icon::check());
            draw->AddText(ImVec2(min.x + (box - mark.x) * 0.5f, min.y + (box - mark.y) * 0.5f),
                          ImGui::GetColorU32(imshell::CurrentTheme().background), icon::check());
        }
        const std::string label = std::string(icon::label(icon::key(), "  ").c_str()) + key;
        draw->AddText(ImVec2(min.x + box + 12, at.y + (h - ImGui::GetTextLineHeight()) * 0.5f), ImGui::GetColorU32(colors.text), label.c_str());
        if (hasPublic) {
            ImGui::SameLine(0, 8);
            if (imshell::IconButton(icon::copy(), imshell::ButtonVariant::Secondary, ImVec2(h, h))) {
                ImGui::SetClipboardText(machinePublic[key].c_str());
                machineNotice = "Public key copied. Add it to ~/.ssh/authorized_keys on the machine.";
            }
        }
        ImGui::SameLine(0, 8);
        if (imshell::IconButton(icon::trash(), imshell::ButtonVariant::Secondary, ImVec2(h, h))) {
            Ssh::removeKey(key);
            machineKeysStale = true;
        }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    const ImVec2 third((ImGui::GetContentRegionAvail().x - 16) / 3, 0);
    if (imshell::Button("Import", imshell::ButtonVariant::Secondary, third)) {
        std::error_code ec;
        const std::string tmp = std::string(homeEnv() ? homeEnv() : "") + "/tmp";
        std::filesystem::create_directories(tmp, ec);
        // the picker copies the file here; its text goes to the keychain and the copy is deleted
        imshell::OpenFileDialog({}, [this](const std::string& path) {
            std::ifstream in(path, std::ios::binary);
            std::string pem(std::istreambuf_iterator<char>(in), {});
            std::error_code rm;
            std::filesystem::remove(path, rm);
            machineKeep(std::filesystem::path(path).filename().string(), pem);
        }, tmp);
    }
    ImGui::SameLine(0, 8);
    if (imshell::Button("Paste", imshell::ButtonVariant::Secondary, third)) {
        std::string name = "pasted key";
        for (int n = 2; std::ranges::find(machineKeys, name) != machineKeys.end(); ++n) {
            name = "pasted key " + std::to_string(n);
        }
        const char* clip = ImGui::GetClipboardText();
        machineKeep(name, clip ? clip : "");
    }
    ImGui::SameLine(0, 8);
    if (imshell::Button("Generate", imshell::ButtonVariant::Secondary, third)) {
        for (int n = 1;; ++n) {
            keyLabel = std::format("ED25519-{:02}", n);
            if (std::ranges::find(machineKeys, keyLabel) == machineKeys.end()) {
                break;
            }
        }
        keyPass.clear();
        keyShow = false;
        keyError.clear();
        keySheet = true;
        ImGui::OpenPopup("##keySheet");
    }
    ImGui::Checkbox("Remember passphrases", &machineRemember);
    // a notice slot that is always there: a message must not grow and re-centre the sheet
    ImGui::BeginChild("##notice", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 3), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (!machineNotice.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
        ImGui::TextWrapped("%s", machineNotice.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    keySheetDraw();
    if (done || (!nested && ImGui::IsKeyPressed(ImGuiKey_Escape))) {
        keysSheet = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// the sheet that makes a key: a label, the type and an optional passphrase; Save makes it
void App::keySheetDraw() {
    const Colors colors = themeColors();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, vp->WorkSize.x - 16), 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool open = ImGui::BeginPopupModal("##keySheet", nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (!open) {
        keySheet = false;
        return;
    }
    const float x0 = ImGui::GetCursorPosX();
    const float width = ImGui::GetContentRegionAvail().x;
    bool save = false, cancel = false;
    cancel = imshell::Button("Cancel", imshell::ButtonVariant::Ghost);
    ImGui::SameLine(x0 + (width - ImGui::CalcTextSize("Generate Key").x) / 2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Generate Key");
    ImGui::SameLine(x0 + width - 64);
    save = imshell::Button("Save", imshell::ButtonVariant::Primary, ImVec2(64, 0));
    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));

    ui::BeginCard("##keyFields");
    ui::TextField("Label", keyLabel, {.error = keyError.empty() ? nullptr : keyError.c_str()});
    if (keyError.empty()) {
        ImGui::Dummy(ImVec2(0, ImGui::GetTextLineHeight())); // the error's line is reserved
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    ImGui::TextColored(colors.overlay1, "Type");
    ImGui::TextUnformatted("ED25519");
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    ui::TextField("Passphrase", keyPass,
                  {.placeholder = "Optional",
                   .hint = "Locks the key (bcrypt, 16 rounds, AES-256). Leave it empty for none.",
                   .password = !keyShow});
    ImGui::Checkbox("Show", &keyShow);
    ui::EndCard();

    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
    ui::BeginCard("##keySave");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Save passphrase");
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 48);
    imshell::ToggleButton("##savePass", &machineRemember);
    ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
    ImGui::TextWrapped("Keeps the passphrase in the Keychain, so signing in does not ask for it. "
                       "Off: you type it each time.");
    ImGui::PopStyleColor();
    ui::EndCard();

    if (save) {
        std::string error;
        std::string pub;
        if (keyLabel.empty()) {
            keyError = "Give the key a label.";
        } else if (std::ranges::find(machineKeys, keyLabel) != machineKeys.end()) {
            keyError = "A key with that label already exists.";
        } else if (pub = Ssh::generateKey(keyLabel, error, keyPass, machineRemember); pub.empty()) {
            keyError = error;
        } else {
            ImGui::SetClipboardText(pub.c_str());
            machineError.clear();
            machineNotice = "New key made. Its public key is copied: add it to ~/.ssh/authorized_keys on the machine, then tap Add.";
            machineKeysStale = true;
            cancel = true;
        }
    }
    if (cancel || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        keySheet = false;
        keyPass.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// keeps a picked or pasted private key; a host already typed is tried again with it
void App::machineKeep(const std::string& name, std::string pem) {
    std::string error;
    machineError.clear();
    if (pem.size() > 64 * 1024) {
        machineError = "That is too big to be a key.";
        return;
    }
    if (!pem.empty() && pem.back() != '\n') {
        pem += '\n'; // the parser wants the final line break
    }
    if (Ssh::importKey(name, pem, error)) {
        machineKeysStale = true;
        machineRetry = machineInput[0] != '\0';
    } else {
        machineError = error;
    }
}

// the settings, over the app, one page at a time: closed by its x, escape, or a click outside
void App::settingsDraw() {
    const Colors colors = themeColors();
    if (std::exchange(settingsWant, false)) {
        ImGui::OpenPopup("##settings");
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const bool narrow = vp->WorkSize.x < 640;
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.0f, vp->WorkSize.x - 32), std::min(440.0f, vp->WorkSize.y - 32)));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 18));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool shown = ImGui::BeginPopupModal(
        "##settings", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (!shown) {
        return;
    }
    const float button = ImGui::GetFrameHeight();
    ImGui::PushFont(nullptr, 20.0f);
    ImGui::TextUnformatted("Settings");
    ImGui::PopFont();
    // the search: it opens the first page that has the word, and dims the pages that do not
    static char settingsFind[64] = "";
    static const char* const words[5] = {"appearance theme color colour dark light palette", "agents agent claude codex gemini model permission default",
                                         "machines machine ssh host remote server connect", "alerts alert notification notify sound bell",
                                         "about version update license info"};
    const auto pageHas = [&](int i) {
        std::string want = settingsFind, have = words[i];
        std::ranges::transform(want, want.begin(), [](unsigned char c) { return std::tolower(c); });
        return want.empty() || have.find(want) != std::string::npos;
    };
    if (!narrow) {
        ImGui::SameLine(0, 24);
        ImGui::SetNextItemWidth(std::min(220.0f, ImGui::GetContentRegionAvail().x - button - 24));
        if (ImGui::InputTextWithHint("##settingsFind", "Search settings", settingsFind, sizeof(settingsFind)) && !pageHas(settingsTab)) {
            for (int i = 0; i < 5; ++i) {
                if (pageHas(i)) {
                    settingsTab = i;
                    break;
                }
            }
        }
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - button);
    bool close = imshell::IconButton(icon::xmark(), imshell::ButtonVariant::Secondary, ImVec2(button, button));
    ImGui::Dummy(ImVec2(0, Theme::Spacing::M));

    // the pages: a list at the left, a row of them when the window is narrow
    struct Page {
        const char* icon;
        const char* name;
    };
    static const Page pages[] = {{icon::palette(), "Appearance"}, {icon::robot(), "Agents"}, {icon::server(), "Machines"},
                                     {icon::bell(), "Alerts"},        {icon::circle_info(), "About"}};
    if (narrow) {
        // five equal cells, each icon centred; a plain button, since a selectable would close the dialog
        const float cell = ImGui::GetContentRegionAvail().x / 5, height = button + 8;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (int i = 0; i < 5; ++i) {
            ImGui::SetCursorScreenPos(ImVec2(origin.x + i * cell, origin.y));
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##tab", ImVec2(cell, height))) {
                settingsTab = i;
            }
            const bool on = settingsTab == i, hot = ImGui::IsItemHovered();
            const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
            if (on || hot) {
                draw->AddRectFilled(ImVec2(min.x + 3, min.y), ImVec2(max.x - 3, max.y),
                                    ImGui::GetColorU32(on ? colors.surface1 : colors.surface0), Round::Row);
            }
            const ImVec2 size = ImGui::CalcTextSize(pages[i].icon);
            draw->AddText(ImVec2(min.x + (cell - size.x) * 0.5f, min.y + (height - size.y) * 0.5f),
                          ImGui::GetColorU32(on ? colors.text : colors.overlay1), pages[i].icon);
            if (hot) {
                tip("%s", pages[i].name);
            }
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height + Theme::Spacing::S));
        ImGui::Dummy(ImVec2(0, 0));
    }
    // the list at the left and the page beside it, with a divider between that does not move
    const auto navRows = [&] {
        for (int i = 0; i < 5; ++i) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable(("##page" + std::to_string(i)).c_str(), settingsTab == i, 0, ImVec2(0, 30))) {
                settingsTab = i;
            }
            // the icon and the name each at their own column: the glyphs differ in width
            const float textY = at.y + (30 - ImGui::GetTextLineHeight()) / 2;
            const ImU32 ink = ImGui::GetColorU32(!pageHas(i) ? colors.surface2 : settingsTab == i ? colors.text : colors.subtext0);
            ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + 10, textY), ink, pages[i].icon);
            ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + 38, textY), ink, pages[i].name);
        }
    };
    const auto pageBody = [&] {
    const auto heading = [&](const char* title, const char* about) {
        ImGui::TextColored(colors.overlay1, "%s", title);
        if (about) {
            ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay0);
            ImGui::TextWrapped("%s", about);
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
    };
    switch (settingsTab) {
    case 0: { // the look: one of imshell's themes
        heading("APPEARANCE", nullptr);
        // a grid of cards, each a small mock window drawn in that theme's own colours
        const auto& themes = imshell::Themes();
        constexpr float gap = 10, previewHeight = 64;
        const float width = ImGui::GetContentRegionAvail().x;
        const int columns = std::max(2, static_cast<int>((width + gap) / (140 + gap)));
        const float card = (width - gap * (columns - 1)) / columns;
        const float cell = previewHeight + ImGui::GetTextLineHeight() + 10;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const auto ink = [](const ImVec4& c) { return ImGui::GetColorU32(c); };
        int index = 0;
        for (const auto& theme : themes) {
            const ImVec2 at(origin.x + (index % columns) * (card + gap), origin.y + (index / columns) * (cell + gap));
            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(theme.id);
            const bool pick = ImGui::InvisibleButton("##theme", ImVec2(card, cell));
            const bool chosen = theme.id == data.theme, hot = ImGui::IsItemHovered();
            ImGui::PopID();
            const ImVec2 to(at.x + card, at.y + previewHeight);
            draw->AddRectFilled(at, to, ink(theme.background), 8);
            // the side panel, then a title, two quiet lines, a button and the code colours
            draw->AddRectFilled(at, ImVec2(at.x + card * 0.24f, to.y), ink(theme.sidebar), 8, ImDrawFlags_RoundCornersLeft);
            const float x = at.x + card * 0.24f + 10, room = card * 0.76f - 20;
            draw->AddRectFilled(ImVec2(x, at.y + 10), ImVec2(x + room * 0.5f, at.y + 15), ink(theme.foreground), 2);
            draw->AddRectFilled(ImVec2(x, at.y + 22), ImVec2(x + room * 0.85f, at.y + 26), ink(theme.mutedForeground), 2);
            draw->AddRectFilled(ImVec2(x, at.y + 31), ImVec2(x + room * 0.6f, at.y + 35), ink(theme.mutedForeground), 2);
            draw->AddRectFilled(ImVec2(x + room * 0.58f, to.y - 18), ImVec2(x + room, to.y - 8), ink(theme.primary), 5);
            const ImVec4 dots[] = {theme.syntax.keyword, theme.syntax.string, theme.syntax.function};
            for (int d = 0; d < 3; ++d) {
                draw->AddCircleFilled(ImVec2(x + 4 + d * 11, to.y - 13), 3.5f, ink(dots[d]));
            }
            // the pick: a ring in this window's accent; hovered: a quiet outline
            draw->AddRect(at, to, ink(chosen ? colors.blue : hot ? colors.overlay1 : theme.border), 8, 0, chosen ? 2.5f : 1);
            const float line = ImGui::GetTextLineHeight();
            draw->AddText(ImVec2(at.x + 2, to.y + 6), ink(chosen ? colors.text : colors.subtext0), theme.name);
            if (chosen) {
                draw->AddText(ImVec2(at.x + card - ImGui::CalcTextSize(icon::check()).x - 2, to.y + 6 + (line - ImGui::GetFontSize()) * 0.5f),
                              ink(colors.blue), icon::check());
            }
            if (pick) {
                applyTheme(theme.id);
                save();
            }
            ++index;
        }
        const int rows = (index + columns - 1) / columns;
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (cell + gap)));
        ImGui::Dummy(ImVec2(0, 0));
        break;
    }
    case 1:
        heading("AGENTS", "Turn on the ones you use, and install what is missing.");
        agentRows(true);
        break;
    case 2: { // the computers reached over ssh, and this one
        heading("MACHINES", "Your computers, reached over ssh. Their agents and terminals keep running when you disconnect.");
        // a row: the name and what is known of it, a dot (green: connected) and, at the right, a trash button
        const auto machine = [&](const std::string& name, const std::string& detail, bool live, bool removable) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float right = at.x + ImGui::GetContentRegionAvail().x;
            const float line = ImGui::GetTextLineHeight();
            const float rowH = line * 2 + 14;
            ImGui::TextUnformatted(name.c_str());
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + line + 3));
            ImGui::TextColored(colors.overlay1, "%s", detail.c_str());
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(right - 40, at.y + rowH / 2 - 4), 4, // the same column on every row
                                                        ImGui::GetColorU32(live ? colors.green : colors.surface2));
            bool forget = false;
            if (removable) {
                const float compact = ImGui::GetFrameHeightWithSpacing() - ImGui::GetStyle().ItemSpacing.y - 4;
                ImGui::SetCursorScreenPos(ImVec2(right - 24, at.y + rowH / 2 - 4 - compact / 2));
                ImGui::PushID(name.c_str());
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_Text, colors.overlay1);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
                forget = ImGui::SmallButton(icon::trash());
                ImGui::PopStyleColor(2);
                ImGui::PopStyleVar();
                if (ImGui::IsItemHovered()) {
                    tip("Forget this machine");
                }
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + rowH));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0, 2));
            return forget;
        };
        machine(computerName(), "ImCode " IMCODE_VERSION, true, false);
        const std::vector<std::string> hosts = machineHosts();
        if (hosts.empty()) {
            ImGui::TextColored(colors.overlay1, "No other machines yet.");
        }
        for (const auto& host : hosts) {
            const auto there = std::ranges::count(data.projects, host, &Store::Project::host);
            const bool live = Ssh::connected(host);
            std::string detail = live ? "Connected" : "Not connected";
            if (there > 0) {
                detail += "  ·  " + std::to_string(there) + (there == 1 ? " project" : " projects");
            }
            if (machine(host, detail, live, there == 0)) {
                std::erase(data.machines, host);
                save();
                break; // the list changed under the loop
            }
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::M));
        if (imshell::Button("Add a machine", imshell::ButtonVariant::Secondary)) {
            machineAddingIn = true; // over the settings
            machineFocus = true;
            machineError.clear();
            machineAskSecret = false;
            machineSecret.clear();
            machineTrying.clear();
            machineInput[0] = 0;
        }
        break;
    }
    case 3: { // what the system tells the user
        heading("ALERTS", "Notify when");
        bool changed = ImGui::Checkbox("A thread needs your answer", &data.notifyAnswer);
        changed |= ImGui::Checkbox("A thread finishes", &data.notifyFinished);
        changed |= ImGui::Checkbox("Also for threads in the background while the window is open", &data.notifyOthers);
        if (changed) {
            save();
        }
#if !TARGET_OS_IPHONE && !defined(__ANDROID__)
        heading("BACKGROUND", "When the window is closed");
        if (ImGui::Checkbox("Keep working in the background, so closing the window leaves threads running", &data.keepWorking)) {
            save();
        }
        if (data.keepWorking != static_cast<bool>(client)) {
            ImGui::TextColored(colors.overlay1, "Takes effect the next time ImCode opens.");
        }
        if (client && ImGui::Button("Close Background")) {
            closeBackground();
        }
        if (ImGui::Checkbox("Keep ImCode running in the tray, so threads keep working", &data.keepRunning)) {
            save();
            applyTray();
        }
#endif
        break;
    }
    default: // which build this is: what to quote when something is off
        heading("ABOUT", nullptr);
        {
            // 64 points of a 64 pixel picture: whole pixels at 1x and 2x, so the edges stay sharp
            auto logo = icons.find("imcode");
            if (logo == icons.end()) {
                const EmbeddedImage* image = findEmbeddedImage("imcode");
                logo = icons.emplace("imcode", image && upload ? imshell::LoadTexture(image->data, image->size, upload) : ImTextureID{}).first;
            }
            if (logo->second != ImTextureID{}) {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddImage(logo->second, at, ImVec2(at.x + 64, at.y + 64));
                ImGui::Dummy(ImVec2(64, 64));
                ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
            }
        }
        {
            // click to copy what to quote in a report: the version and the commit
            const ImVec2 from = ImGui::GetCursorScreenPos();
            ImGui::TextColored(colors.subtext0, "ImCode " IMCODE_VERSION "  " IMCODE_COMMIT);
            ImGui::SameLine(0, Theme::Spacing::S);
            ImGui::TextColored(colors.overlay0, "%s", icon::copy());
            if (ImGui::IsMouseHoveringRect(from, ImGui::GetItemRectMax())) { // the line and its icon are one target
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                tip("Copy the version and commit");
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    ImGui::SetClipboardText("ImCode " IMCODE_VERSION " " IMCODE_COMMIT);
                    ui::Toast("Copied", ui::Tone::Success, 2);
                }
            }
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        if (imshell::Button("Copy Trace Log", imshell::ButtonVariant::Secondary)) {
            // the end of this run's log: timings and names only, never message text
            const std::string log = trace::tail(1 << 20);
            trace::act("copy-trace", std::format("bytes={}", log.size()));
            if (log.empty()) {
                ui::Toast("The trace log is off or empty", ui::Tone::Warning, 3);
            } else {
                ImGui::SetClipboardText(log.c_str());
                ui::Toast("Trace copied", ui::Tone::Success, 2);
            }
        }
        if (ImGui::IsItemHovered()) {
            tip("Copies the end of this run's trace log (at most the last 1 MB) with its machine and build header. It holds what you did by name (switching threads, sending, panels), timings, errors, memory use and counts: never message text, file contents, tokens or paths beyond file names");
        }
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        if (imshell::Button("Clear Remote Cache", imshell::ButtonVariant::Secondary)) {
            History::clearCache();
            ui::Toast("Remote conversation cache cleared", ui::Tone::Success, 2);
        }
        if (ImGui::IsItemHovered()) {
            tip("Threads on another machine open from a copy of the end of their transcript kept in this app's data folder (remote-cache, at most 50 MB, oldest dropped first). It is the same text as the file on that machine, so it holds your messages and the agent's replies: clear it here, or delete the folder");
        }
#ifdef IMCODE_UPDATER
        ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
        const bool available = imshell::updater::Available();
        if (imshell::Button(available ? ("Update to " + imshell::updater::LatestVersion()).c_str() : "Check for Updates",
                            available ? imshell::ButtonVariant::Primary : imshell::ButtonVariant::Secondary)) {
            imshell::updater::Check();
        }
#endif
        break;
    }
    };
    static float navWidth = 160;
    if (narrow) {
        ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
        pageBody();
        ImGui::EndChild();
    } else if (imshell::BeginResizable("##settingsSplit", {.disabled = true,
                                                            .line = ImGui::GetColorU32(colors.surface1),
                                                            .lit = ImGui::GetColorU32(colors.surface1)})) {
        if (imshell::ResizablePanel({.size = &navWidth, .fixed = true})) {
            navRows();
        }
        if (imshell::ResizablePanel({.childFlags = ImGuiChildFlags_AlwaysUseWindowPadding})) {
            pageBody();
        }
        imshell::EndResizable();
    }
    const bool nested = machineDialog(true); // the dialog over it takes escape and a click outside
    if (!nested) { // the dialog over it takes these
        close |= ImGui::IsKeyPressed(ImGuiKey_Escape);
        close |= ImGui::IsMouseClicked(0) &&
                 !ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows |
                                         ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    }
    if (close) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void App::onboarding() {
    const Colors colors = themeColors();
    const bool narrow = ImGui::GetContentRegionAvail().x < 560;
    const float width = std::min(720.0f, ImGui::GetContentRegionAvail().x - 2 * Theme::Spacing::XL);
    ImGui::SetCursorPos(ImVec2((ImGui::GetWindowWidth() - width) * 0.5f, narrow ? 24 : 72));
    ImGui::BeginChild("onboarding", ImVec2(width, 0));

    const std::string hostName = computerName();
    ImGui::PushFont(nullptr, 24.0f);
    ImGui::TextUnformatted("Welcome to ImCode");
    ImGui::PopFont();
    // the phone runs no agent and keeps no project: it reaches the agents of other machines over ssh
    constexpr bool remoteOnly = TARGET_OS_IPHONE;
    if (remoteOnly) {
        wrapped(colors.subtext0, "Your agents run on your own computers. ImCode reaches them over ssh.");
    } else {
        ImGui::TextColored(colors.subtext0, "Setting up %s.", hostName.c_str());
    }
    ImGui::Dummy(ImVec2(0, Theme::Spacing::XL));

    // folders and conversations the agents' own clis left here
    std::set<std::string> folders;
    if (remoteOnly) {
        beginSection("Machines", narrow);
        if (data.machines.empty()) {
            wrapped(colors.subtext0, "None yet. Add the computer your agents run on.");
        }
        for (const auto& host : data.machines) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(colors.overlay1, "%s", icon::server());
            ImGui::SameLine(0, 12);
            ImGui::TextUnformatted(host.c_str());
        }
        if (imshell::Button("Add a machine", imshell::ButtonVariant::Secondary)) {
            machineAdding = machineFocus = true;
        }
        endSection();
    } else {
        beginSection("Agents", narrow);
        agentRows(narrow);
        endSection();

        for (const auto& found : scan.history) {
            folders.insert(found.cwd);
        }
        beginSection("Projects", narrow);
        if (folders.empty()) {
            ImGui::TextColored(colors.subtext0, "%s",
                               scanned ? "No earlier agent sessions found on this machine."
                                       : "Looking for earlier sessions");
        } else {
            ImGui::Checkbox((std::format("Import {} projects", folders.size()) +
                             (narrow ? "" : " and their threads"))
                                .c_str(),
                            &importHistory);
            wrapped(colors.subtext0, narrow ? "And their threads, from your Claude Code and Codex history"
                                            : "From your Claude Code and Codex history");
        }
        endSection();

        beginSection("Phone", narrow);
        wrapped(colors.subtext0, icon::label(icon::mobile_screen(), "  Use imcode on your phone: not yet").c_str());
        endSection();
    }
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::L));

    const bool import = importHistory && !folders.empty();
    const std::string label =
        import ? std::format("Import {} projects and start", folders.size()) : "Start";
    const float buttonWidth = ImGui::CalcTextSize(label.c_str()).x + 2 * Theme::Spacing::XL;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - buttonWidth);
    ImGui::BeginDisabled(remoteOnly ? data.machines.empty() : (!scanned || !installing.empty()));
    if (imshell::Button(label.c_str(), imshell::ButtonVariant::Primary, ImVec2(buttonWidth, 0))) {
        for (const auto& found : import ? scan.history : std::vector<History::Found>{}) {
            const bool have = std::ranges::any_of(data.threads, [&](const auto& t) {
                return t->sessionId == found.sessionId;
            });
            if (have) {
                continue;
            }
            addProject("", found.cwd);
            auto thread = std::make_unique<Thread>(found.cwd, found.agentId);
            thread->title = found.title;
            thread->sessionId = found.sessionId;
            thread->updatedAt = found.updatedAt;
            addThread(std::move(thread));
        }
        data.onboarded = true;
        save();
        project = data.projects.empty() ? -1 : 0;
        if (project >= 0 && (remoteOnly || !data.agents.empty())) {
            newThread(project, remoteOnly ? "" : data.agents.front()); // "": the first agent offered
        }
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

// the first time a machine is reached: its agents' earlier sessions are looked for there
void App::offerImport(const std::string& host) {
    if (std::ranges::find(data.importAsked, host) != data.importAsked.end()) {
        return;
    }
    data.importAsked.push_back(host);
    save();
    if (projectOn(host) >= 0 || hostImport.op.isRunning()) {
        return; // it has projects already
    }
    hostImport.host = host;
    hostImport.found.clear();
    hostImport.op.start([host] { return History::scanRemote(host); });
}

// found something: a dialog offers them as projects and threads. nothing found: nothing shows
void App::importDialog() {
    HostImport& in = hostImport;
    in.op.check([&](std::vector<History::Found> found) {
        std::erase_if(found, [&](const History::Found& f) {
            return std::ranges::any_of(data.threads, [&](const auto& t) { return t->sessionId == f.sessionId; });
        });
        in.found = std::move(found);
        in.wantOpen = !in.found.empty();
    });
    if (std::exchange(in.wantOpen, false)) {
        ImGui::OpenPopup("##importThreads");
    }
    const Colors colors = themeColors();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, vp->WorkSize.x - 32), 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, colors.mantle);
    ImGui::PushStyleColor(ImGuiCol_Border, colors.overlay0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, Round::Dialog);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 18));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    const bool shown = ImGui::BeginPopupModal("##importThreads", nullptr,
                                              ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                  ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    if (!shown) {
        return;
    }
    std::set<std::string> folders;
    for (const auto& f : in.found) {
        folders.insert(f.cwd);
    }
    ImGui::PushFont(nullptr, 18.0f);
    ImGui::TextUnformatted(("Import from " + in.host).c_str());
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::S));
    ImGui::PushStyleColor(ImGuiCol_Text, colors.subtext0);
    ImGui::TextWrapped("Your Claude Code and Codex history on this machine has %zu project%s with %zu thread%s. "
                       "Import them to pick up where you left off.",
                       folders.size(), folders.size() == 1 ? "" : "s", in.found.size(), in.found.size() == 1 ? "" : "s");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, Theme::Spacing::L));
    const float width = 96;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 2 * width - ImGui::GetStyle().ItemSpacing.x);
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape);
    if (imshell::Button("Skip", imshell::ButtonVariant::Secondary, ImVec2(width, 0))) {
        close = true;
    }
    ImGui::SameLine();
    if (imshell::Button("Import", imshell::ButtonVariant::Primary, ImVec2(width, 0))) {
        for (const auto& found : in.found) {
            addProject(in.host, found.cwd);
            auto thread = std::make_unique<Thread>(found.cwd, found.agentId, in.host);
            thread->title = found.title;
            thread->sessionId = found.sessionId;
            thread->updatedAt = found.updatedAt;
            addThread(std::move(thread));
        }
        save();
        selectMachine(in.host); // the list shows that machine's threads
        close = true;
    }
    if (close) {
        in.found.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

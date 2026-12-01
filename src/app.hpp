#pragma once

#include "IconsFontAwesome6.h"
#include "icons.hpp"
#include "platform.hpp"
#include "acp_host/host.hpp"
#include "acp_host/registry.hpp"
#include "core_client.hpp"
#include "core_link.hpp"
#include "remote_core.hpp"
#include "git.hpp"
#include "git_graph.hpp"
#include "history.hpp"
#include "imshell/app.hpp"
#include "imshell/editor.hpp"
#include "imshell/frames.hpp"
#include "ssh.hpp"
#include "ssh_config.hpp"
#include "store.hpp"
#include "terminal.hpp"
#include "watch.hpp"
#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <map>
#include <chrono>
#include <set>
#include <string>
#include <vector>

// a group of resizable panels shows a half-laid-out frame when it first appears. that frame is
// laid out as usual and covered with the window's own colour, and the next one asked for
struct Settle {
    int drawnAt = -10; // the frame it was last drawn on
    // true on the first frame of a run of frames; `enable` false: not drawn now (a later run starts anew)
    bool first(bool enable = true) {
        if (!enable) {
            return false;
        }
        const int frame = ImGui::GetFrameCount();
        const bool starts = drawnAt < frame - 1;
        drawnAt = frame;
        return starts;
    }
};
struct CoverFirstFrame {
    ImVec2 min, max;
    bool on;
    CoverFirstFrame(bool first, ImVec2 size) : min(ImGui::GetCursorScreenPos()), max(min.x + size.x, min.y + size.y), on(first) {
        if (on) {
            imshell::requestFrames();
        }
    }
    ~CoverFirstFrame() {
        if (on) {
            ImGui::GetForegroundDrawList()->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_WindowBg));
        }
    }
};

// the window: onboarding, then a sidebar of threads and the open thread. one file per
// screen part (onboarding.cpp, palette.cpp, sidebar.cpp, thread_view.cpp, terminal_view.cpp,
// files_view.cpp)
// corner radii, one scale for the whole app: dialogs and popups, big panels (composer, message
// bubble), and rows, chips and hover fills
namespace Round {
    constexpr float Dialog = 6, Panel = 8, Row = 4;
} // namespace Round

// the panels start this far above the main window's padding, so the conversation header sits close to the top; sidebar() adds it back inside
constexpr float kPanelTopShift = 16;

// a title-bar icon button: larger on a phone, where a finger presses it
inline ImVec2 barButtonSize() {
    return TARGET_OS_IPHONE ? ImVec2(36, 28) : ImVec2(30, 22);
}

struct App : imshell::Delegate {
    imshell::App* shell = nullptr; // the window: uploads textures
    bool headless = false;        // no window (headless.cpp): frames are drawn into memory
    std::function<ImTextureID(const uint8_t* rgba, int width, int height)> upload;
    Store::Data data;
    std::filesystem::path dataDir_; // the saved data (Store): state.json and settings.json
    int current = -1; // index into data.threads
    long long leaveCount_ = 0; // counts selections, to order idle threads by when they were left
    int project = -1; // the folder new threads go to
    int filterProject = -1; // the sidebar lists this project's threads; -1 = all projects
    char projectSearch[64] = {};
    bool showArchived = false; // the sidebar lists the archived threads instead
    int renaming = -1;         // the thread whose name is being edited in the list
    std::string renameText;
    char input[8192] = {};
    std::vector<std::string> attachments; // files for the next message: picked, or dropped on the window
    // what each thread's view was left as: switching away and back restores it (the draft, and where the transcript was)
    struct ViewState {
        float scrollY = 0;
        bool atBottom = true;
        std::string draft;
        std::vector<std::string> attachments;
        int caret = 0, selA = 0, selB = 0;
    };
    std::map<const Thread*, ViewState> views;
    std::optional<float> restoreScroll; // the transcript goes here on its next frame
    std::vector<std::string> dropped;     // files dropped on the window, placed after the frame is drawn
    void handleDrops();
    void dropIndicator(); // while files are dragged over the window: an outline where they would land
    ImVec2 composerMin, composerMax; // the message box, in the frame composerFrame
    int composerFrame = -1;
    void transferCard(); // the transfer in flight, over the window
    char search[128] = {};
    // below 0 = bring the transcript to its end (for that many frames): a thread was opened or the user sent something.
    // what the agent writes does not move it (the user may be reading further up)
    int shownRevision = -3;
    bool focusInput = false;
    std::string pressedSession; // a notification clicked: its thread opens next frame
    std::string openFolder; // `imcode <folder>`: opened as a project with a new thread
    int recall = -1; // the sent prompt shown by up/down, counted back from the newest; -1 = none
    bool settingsWant = false;
    int settingsTab = 0;            // the page of the settings dialog
    bool machineAdding = false;     // asked for the add dialog over the app
    bool machineAddingIn = false;   // ... and over the settings (a popup opens at the level it is asked at)
    bool machineDone = false;       // the machine was reached and saved: the dialog closes
    bool machineScanning = false;   // reached; the dialog stays up while its earlier sessions are looked for
    bool machineFocus = false;
    char machineInput[256] = "";
    std::string machineError, machineSecret; // the add dialog: what failed, and a password it may ask for
    bool machineAskSecret = false;
    bool machineRetry = false;       // a key was imported: connect again
    bool keySheet = false;           // the new-key sheet is up over the add dialog
    bool keyShow = false;            // ... its passphrase shown
    std::string keyLabel, keyPass, keyError;
    void keySheetDraw();
    bool keysSheet = false;          // the keys sheet is up over the add dialog
    void keysSheetDraw();
    bool machineRemember = true;     // keep the passphrase that unlocked a key
    std::string machineKey;          // the imported key chosen for this machine; empty = any
    void machineKeep(const std::string& name, std::string pem); // imports a key, then connects again
    bool machineKeysStale = true;    // reread the keychain's key names
    std::vector<std::string> machineKeys;
    std::map<std::string, std::string> machinePublic; // key name -> its public key line, for generated keys
    std::string machineNotice;       // what the key buttons did
    std::string pickError; // the machine picked in the sidebar could not be reached
    // where each machine stands ("connecting", "connected", "failed"): from the picks, the add dialog and the reconnect check
    struct HostLink {
        std::string state, reason;
    };
    std::map<std::string, HostLink> hostLinks;
    void setHostLink(const std::string& host, const char* state, const std::string& reason = ""); // traces a change
    HostLink hostStatus(const std::string& host) const; // connected wins over what was last said
    bool machineDialog(bool inSettings);
    // the first time a machine is reached: its earlier agent sessions, offered as projects and threads
    struct HostImport {
        std::string host;
        std::vector<History::Found> found;
        bool wantOpen = false;
        AcpHost::AsyncOp<std::vector<History::Found>> op;
    } hostImport;
    void offerImport(const std::string& host);
    void importDialog();
    // connecting to a host, off the ui thread: the add dialog tries the typed one, the sidebar the one picked
    struct MachineTry {
        std::string typed, host;
        bool ok = false;
        Ssh::Error error;
    };
    AcpHost::AsyncOp<MachineTry> machineOp, pickOp;
    std::string machineTrying; // the host the add dialog waits for
    void selectMachine(const std::string& host); // the working machine: "" = this computer
    void showMachines(bool all, const std::string& host); // the pill: every machine (all) or the one host ("" = this computer), tree and pill together
    // the sidebar tree connects a machine when it is opened: one try at a time per machine, off the ui thread
    std::map<std::string, std::unique_ptr<AcpHost::AsyncOp<MachineTry>>> connectOps;
    void connectMachine(const std::string& host, const char* reason); // reason: expand, reconnect, refresh
    void pollConnects();
    void refreshMachine(const std::string& host); // the core of that machine lists its threads again
    [[nodiscard]] bool expanded(const std::string& key) const;
    void setExpanded(const std::string& key, bool on);
    void recordPick(const std::string& key, const std::string& file); // a file taken from the @ list: it ranks higher next time
    std::vector<std::string> machineHosts() const; // the ones added, then those a project is on
    int projectOn(const std::string& host) const; // the first project there, or -1
    // the sidebar lists one project (index) or all (-1); remembered for the working machine unless told not to
    void setFilter(int index, const char* via, bool remember = true);
    // the working machine is host now: its remembered filter, else the one carried over from the machine left
    void filterForMachine(const std::string& host, const Store::Project& carry);
    int switchProjectTo = -1; // picked in the projects popup: applied after the frame's ui
    bool sidebarOpen = false; // narrow windows (phones): the thread list covers the thread
    ImFont* phoneFont = nullptr; // ios: the proportional faces of the thread list (null elsewhere)
    ImFont* phoneBold = nullptr;
    bool devOpenModels = false; // ui checks: open the model popup once
    bool devModeSet = false;    // ui checks: ;mode:<value>; applied
    // a shell per thread in its folder, started when its panel is first shown
    std::map<const Thread*, std::unique_ptr<Terminal>> terminals;
    // per thread: the runs of tool calls opened (by their first item), and when the running turn began
    std::map<const Thread*, std::set<size_t>> openGroups;
    std::map<const Thread*, std::chrono::steady_clock::time_point> turnSince;
    // cmd+f over the open thread: the matching items, the one shown, and where each item was drawn
    struct Find {
        bool open = false, focus = false, jump = false;
        char query[256] = "";
        int at = 0;
        std::vector<size_t> hits;
        std::vector<float> itemY;
    } find;
    bool terminalOpen = false;                       // the open thread's panel; each thread keeps its own (terminalShown), and only opening makes a shell
    std::map<const Thread*, bool> terminalShown;
    void closeTerminal(const Thread* t, const char* reason); // the shell ends; the reason goes to the trace
    bool focusTerminal = false;
    std::string terminalRun; // typed into the open thread's terminal once it is up
    bool terminalExited = false; // the open thread's shell ended this frame
    float sidebarWidth = 264;
    float terminalHeight = 240; // pixels

    // the open thread's folder beside the chat: a tree and one file, read-only. loaded off
    // the ui thread: the folder may be on another machine
    struct Files {
        struct Listing {
            int epoch = 0;
            std::string dir, error;
            int gen = 0; // dirGen + allGen when it was asked: older than that, it is stale
            std::vector<Ssh::Entry> entries;
        };
        struct Doc {
            int epoch = 0;
            std::string path, text, note; // note: why nothing, or not all of it, is shown
            std::string image;            // a picture's bytes, in place of text
            std::vector<int> lines;       // where each line starts in text, then text's size
            std::vector<bool> carry;      // per line: it starts inside a block comment
            int widest = 0;               // index of the longest line
        };
        imshell::TextEditor editor; // shows doc
        bool wrap = true;           // soft wrap in the viewer
        // the picture being shown, uploaded from doc.image
        // shortcut: its texture is not freed when another replaces it (imshell has no call for that yet)
        ImTextureID picture{};
        int pictureWidth = 0, pictureHeight = 0;
        std::string picturePath;
        std::string shownPath;      // what the editor holds
        bool open = false;
        bool treeOver = true; // narrow windows: the tree covers the file
        bool toTop = false;   // a new file: scroll back
        float width = 0;      // pixels beside the chat; 0: not sized yet
        float treeWidth = 220;
        float treeScroll = 0;        // the tree's scroll, put back when the file goes
        bool restoreScroll = false;
        Settle settle;
        int epoch = 0;        // bumps with the folder: what was loading for the old one is dropped
        std::string host, cwd;
        std::map<std::string, Listing> dirs; // by path under cwd, "" = cwd itself
        std::map<std::string, int> dirGen;   // a folder's entries changed (watch): its listing is read again
        int allGen = 0;                       // anything may have changed
        int docRev = 0, shownRev = -1;        // the open file was read again: the editor shows the new text
        std::set<std::string> expanded;
        char filter[128] = {};
        Listing index; // every file under cwd, for the filter
        bool indexed = false;
        Doc doc;
        std::string want; // the file to read next
        std::string historyOf; // a file the tree menu asked the history of
        int tab = 0;           // the right panel shows: 0 the files, 1 the changes
        AcpHost::AsyncOp<Listing> listOp, indexOp;
        AcpHost::AsyncOp<Doc> readOp;
        AcpHost::AsyncOp<std::string> downloadOp; // a remote file saved to Downloads: what to say about it
        std::string downloading; // what is in flight, shown as a card at the bottom right; the result is a toast
        bool overTree = false;     // this frame: the pointer is over the tree panel
        std::string hoverDir;      // ... and the folder its row is in (a folder row is itself), "" the root
        ImVec2 treeMin, treeMax;   // this frame: the tree panel, and the row of hoverDir when it is a folder row
        bool hoverFolder = false;
        ImVec2 hoverMin, hoverMax;
        std::optional<std::string> uploadDir; // the folder an upload goes to ("" the root): listed again when it ends
    } files;

    // what is on this machine, looked up off the ui thread (the login shell is slow)
    struct Scan {
        std::vector<bool> ready;    // per catalog entry: it can be launched now
        std::vector<bool> detected; // its own cli is installed: on by default
        std::vector<History::Found> history;
    };
    AcpHost::AsyncOp<Scan> scanOp;
    AcpHost::AsyncOp<std::vector<History::Found>> historyOp; // the clis' sessions, looked at every minute
    // the same for the ssh machines' projects, one host at a time, every five minutes and when a project is added there
    AcpHost::AsyncOp<std::vector<History::Found>> remoteHistoryOp;
    std::string remoteHistoryHost, remoteHistoryWant;
    long long remoteHistoryAtMs = 0;
    size_t remoteHistoryNext = 0;
    long long historyAtMs = 0;
    Scan scan;
    bool scanned = false;
    bool importHistory = true;
    AcpRegistryClient registry;
    std::map<std::string, ImTextureID> icons;
    std::string installing; // agent id whose runtime or binary is being downloaded

    // "Add project": sources, then a host for a remote one, then a folder browser
    struct Palette {
        enum class Step { Actions, Sources, Host, Browse, Link };
        struct Listing {
            bool ok = false;
            Ssh::Error error;
            std::string path;
            std::vector<std::string> dirs;
        };
        bool wantOpen = false;
        bool focus = false;
        Step step = Step::Sources;
        std::string query, secret, error;
        std::string carry;     // the field text to restore once the folder it names is listed
        std::string requested; // the folder last asked for: a typed path is followed once per change
        int arrivals = 0;      // listings that reset the field (not the ones a typed path asked for)
        bool typed = false;    // the listing in flight was asked for by typing: the field is left as it is
        int selected = 0;
        bool askSecret = false;
        std::string host; // empty = this machine
        bool direct = false; // opened on the working machine: it is browsed at once, with no step to go back to
        std::string home, dir;
        std::vector<std::string> dirs;
        AcpHost::AsyncOp<Listing> op;
    } palette;

    // the host: agents are polled here, between frames and while the window is in the
    // background (frames stop then). one lock for the threads; a frame holds it throughout.
    // shortcut: a thread inside the app; its own process with the sync protocol later
    std::mutex hostMutex;
    std::condition_variable_any hostWake;
    std::thread host;
    // reconnect check (focus, wake): the host being tested, and its result for the ui thread
    std::string linkHost, linkCause;
    long long linkStartMs = 0;
    std::atomic<bool> linkBusy{false}, linkDone{false}, linkOk{false};
    std::string linkError; // written before linkDone
    void linkCheck(const char* cause);
    void linkPoll();
    // a wake from sleep: every host with a live agent is probed off the ui thread with a short deadline, and opened again
    // when it went away. the sidebar shows connecting meanwhile; nothing is torn down before the answer
    std::atomic<bool> wokePending{false};
    std::mutex wakeMutex;
    struct WakeResult {
        std::string host;
        bool ok = false;
        std::string error;
    };
    std::vector<WakeResult> wakeDone; // under wakeMutex
    std::set<std::string> wakeBusy;   // the ui thread
    void wakeProbe();
    void watchSleep();
    std::atomic<bool> hostStop{false};
    std::atomic<long long> lastFrameMs{0}; // no frame for a while = nobody is looking
    std::atomic<bool> textInput{false}; // a text field is being typed in: the host thread beats frames for its caret to blink
    void hostLoop();
    void stopHost();

    // imshell::Delegate
    void setup() override;
    void frame() override;
    bool wantsFrames() override;
    void openFile(const std::string& path) override; // dropped on the window: attached
    bool closeRequested() override;                   // hides to the tray instead, when kept running
    void applyTray();                                 // the tray icon follows data.keepRunning

    void save();
    // attached to a core (IMCODE_ATTACH=1, docs/core.md): the threads are mirrors and the agents run there
    std::unique_ptr<CoreLink> link;
    std::unique_ptr<CoreClient> client;
    std::vector<std::unique_ptr<RemoteCore>> remotes; // a core on each machine that can have one, beside this one
    RemoteCore* remoteFor(const std::string& host) const; // its core, when it is up
    nlohmann::json lastState;                  // what the core was last told or told us
    void closeBackground();                    // stop the core and quit; asks first while threads work. caller holds hostMutex
    void endCoreIfNotKept();
    void stopCores();                          // every core this window is attached to saves and exits
    void pushState();                          // the lists and picks the core owns, when they changed
    Thread* addThread(std::unique_ptr<Thread> t, std::function<void(Thread&)> then = {}); // null while the core makes it
    void forgetThread(Thread* t);              // before it leaves the list
    void selectThread(const Thread& t);
    bool attach();
    void trackWindow(); // the window rect, saved a moment after it stops changing
    void applyTheme(const std::string& id); // an imshell theme, kept in the saved data
    void startScan();
    [[nodiscard]] bool agentOn(const std::string& id) const;
    [[nodiscard]] std::vector<const AcpAgentDef*> agentsOn() const;
    void select(int index);
    void dropDraft(); // a thread nothing was sent to is not kept
    int addProject(const std::string& host, const std::string& cwd);
    void newThread(int projectIndex, std::string agentId = "", const char* via = "click"); // no agent: the last one used

    void onboarding();
    void agentRows(bool narrow);
    void settingsDraw();
    // the changes of the open thread's folder since the last commit, in a dialog
    struct Changes {
        bool want = false, reload = false;
        std::string host, cwd;
        std::string from, to; // a turn's trees: what it changed; empty: since the last commit
        std::string title;    // what the dialog says it shows; empty: by from
        std::vector<Git::Change> list;
        int selected = 0;
        float listWidth = 280, listHeight = 200; // the files beside the diff (dialog), above it (docked)
        double readAt = 0;                         // docked: when the list was last read
        Settle settle;
        bool folded[3] = {};  // the list sections folded away: staged, tracked, not tracked
        std::string diffFor; // the file `lines` is (being) read for
        std::vector<Diff::Line> lines;
        AcpHost::AsyncOp<std::vector<Git::Change>> listOp;
        AcpHost::AsyncOp<std::pair<std::string, std::vector<Diff::Line>>> diffOp;
        std::string selKey;                        // the picked row (path, side), kept across reloads
        AcpHost::AsyncOp<std::string> opOp;        // stage, unstage or discard: the error, empty when done
        std::vector<Git::Change> asking;           // files to discard, until the user says yes
        Git::Change hunkFile;                      // a hunk to discard, until the user says yes
        int hunkIndex = -1;
        std::vector<Diff::Line> hunkLines;
        bool askWant = false;
        // the commit bar: a message, then commit (and push), then a pull request
        char message[2048] = "";
        bool pushed = false; // the last commit was pushed: a pull request can follow
        std::string said;    // what git or gh answered when it refused
        struct Done {
            bool ok = false, push = false, pull = false;
            std::string output, url;
        };
        AcpHost::AsyncOp<Done> commitOp;
    };
    Changes changes, dock; // the dialog (what a turn or a commit changed) and the right panel's tab (the folder's)
    void openLink(const std::string& host, std::string url);
    bool followLink(const std::string& url); // a link in a chat message; true when handled
    std::string markdownHost; // the machine of the thread being drawn: a clicked chat link goes through it
    void changesOpen(Thread& t, const std::string& from = "", const std::string& to = "");
    void changesOpenAt(const std::string& host, const std::string& cwd, const std::string& from, const std::string& to,
                       const std::string& title);
    void changesDraw(Changes& c, bool docked); // docked: in the right panel, not the dialog
    void dockOpen(Thread& t);                  // the folder's changes, in the right panel
    // the history of the open thread's repository, as a graph in a dialog
    struct Graph {
        bool want = false, reload = false, done = false;
        std::string host, cwd, path; // path: only the commits that changed this file
        char search[128] = {};       // matches stay lit, the rest dim; Enter jumps to the next
        bool focusSearch = false;
        std::vector<Git::LogEntry> commits;
        std::vector<Git::GraphRow> rows;
        int lanes = 1; // the widest row
        int selected = 0;
        struct Page {
            std::string key; // host and folder it was read for
            size_t skip = 0;
            std::vector<Git::LogEntry> got;
        };
        AcpHost::AsyncOp<Page> op;
        // the selected commit opened out under its row
        bool expanded = false, reveal = false;
        std::map<std::string, Git::CommitDetail> cache; // commits read in full, by hash
        AcpHost::AsyncOp<std::pair<std::string, Git::CommitDetail>> detailOp;
    } graph;
    void graphOpen(Thread& t, const std::string& path = {});
    void graphDraw();
    // the agent log of the open thread: every line in and out
    struct Log {
        bool want = false;
        Thread* thread = nullptr;
        bool follow = true;
    } log;
    void logOpen(Thread& t);
    void logDraw();
    void projectPopup(); // "projects": pick the folder a new thread goes to
    void installAgent(const AcpAgentDef& def);
    void pollInstall();

    void paletteOpen(bool actions = false);
    void paletteGo(const std::string& host, std::string path);
    void paletteDraw();

    void sidebar();
    double uiSidebarMs = 0, uiThreadMs = 0; // this frame's sidebar and thread area: the cause named for a slow frame
    std::string hostLastSlow ="(nothing slow yet)"; // under hostMutex: what the host thread last spent time on
    void traceState();    // the session as act/state/res lines in the trace log
    void sidebarButtons(); // project filter, add project, new thread: in the title bar
    bool barButton(const char* icon, bool on, bool hideIcon = false, float width = 0); // a flat title-bar button
    void newThreadMenu(ImVec2 below); // the agents a new thread can start with
    bool sidebarToggle(bool shown); // the sidebar glyph: a window with a left pane, filled while the list shows

    // the composer's picker: the agent's commands after "/", the project's files after "@"
    struct Picker {
        std::optional<std::string> replace; // the input's new text, set through its callback
        int caret = 0, selA = 0, selB = 0;      // where the input's caret and selection were last frame
        std::optional<std::array<int, 3>> setCaret; // put them back, with `replace`
        int selected = 0;
        std::string dismissed; // the text escape was pressed on: no picker until it changes
        std::map<std::string, std::pair<std::vector<std::string>, double>> cache; // host and folder -> its files, and when read
        AcpHost::AsyncOp<std::pair<std::string, std::vector<std::string>>> op;
        std::map<std::string, std::pair<std::vector<std::pair<std::string, bool>>, double>> pathCache; // host and typed folder -> its entries (name, is a folder), and when read
        AcpHost::AsyncOp<std::pair<std::string, std::vector<std::pair<std::string, bool>>>> pathOp;
    } picker;

    // the open thread's repository: asked again every few seconds, off the ui thread
    Git::Status git;
    std::string gitFor; // host and folder `git` describes
    long long gitAt = 0;
    bool gitDirty = false; // the folder changed (watch): read again, at most twice a second
    AcpHost::AsyncOp<std::pair<std::string, Git::Status>> gitOp;
    // under the composer: the project (click to pick another) and its branch
    void statusLine(Thread& t, float left);
    void attachedRows(float left);
    static bool imageFile(const std::string& path);
    float attachedStrip() const; // what the attachment tiles take above the composer: 0 for none
    struct Thumb {
        ImTextureID tex{};
        int w = 0, h = 0;
    };
    std::map<std::string, Thumb> thumbs; // attachments seen, by path
    // on a host an attachment is copied there as soon as it is added, and its chip shows the path there
    struct Upload {
        enum class State { Queued, Sending, Done, Failed } state = State::Queued;
        std::string remote, error;
    };
    using Uploads = std::vector<std::pair<std::string, Upload>>;
    std::map<std::string, Upload> uploads; // host + "\n" + local path
    AcpHost::AsyncOp<Uploads> uploadOp;
    void attachPoll();
    [[nodiscard]] const Thread* shownThread() const;
    [[nodiscard]] bool remoteComposer() const; // the shown thread is on a host
    [[nodiscard]] bool attachmentsUploading() const; // a file for the shown host is not there yet: sending waits

    // the agent's own mark, tinted like text; a generic one when there is none
    // rowHeight: the height of the row it sits in (a frame-height row of buttons), 0 = a text line
    void agentIcon(const std::string& agentId, float size = 16, float rowHeight = 0);
    void agentIconAt(const std::string& agentId, ImVec2 min, float size); // drawn only, no item

    void threadView(Thread& t);
    void threadHeader(const Thread& t); // project and title for the title bar, over the conversation
    struct {
        bool on = false;
        float left = 0, right = 0; // the conversation's text edges on screen
        std::string project, title, note; // note: a status at the right end ("Reconnecting...")
    } crumb;
    void threadBody(Thread& t);
    void transcriptItem(Thread& t, Item& item, int index, float width);
    // onHunk (changes dialog): a button per hunk, called with its number and 's'tage, 'u'nstage or 'd'iscard
    bool diffBlock(const std::string& path, int added, int removed, const std::vector<Diff::Line>& lines, float maxHeight,
                   const std::function<void(int, char)>& onHunk = nullptr, bool staged = false);
    bool toolGroupRow(Thread& t, size_t from, size_t to, float width, bool shown);
    void composer(Thread& t, float width);

    void toggleTerminal();
    void terminalPanel(Thread& t);

    void filesPoll(); // once per frame: results in, the next load out
    // the folder of the shown thread is watched (here: the system tells; on a host: its helper does);
    // what changed marks the tree, the open file and git stale. without events the polls stay
    std::unique_ptr<FolderWatch> folderWatch;
    std::string watchKey;
    std::chrono::steady_clock::time_point watchRetriedAt{};
    bool watchLinkUp = true;
    void watchPoll(); // once per frame
    [[nodiscard]] bool watching() const {
        return folderWatch && folderWatch->live();
    }
    void showFile(const std::string& path); // under the thread's folder
    // splitWidth: the width shared with the chat on its left; 0 = the panel is alone
    // true when one of its handles was let go: its sizes want saving
    bool filesPanel(Thread& t, bool beside); // true when a divider was let go
};

// a full-width row to click: rounded, lit when chosen or under the mouse. its content is
// drawn after it, over it
// a handle between two panels side by side, as tall as `height`: lit while hovered or
// dragged, with a resting line when `line`. returns how far it was dragged this frame;
// *released is set when the drag ends (time to save)
// shortcut: imshell's Splitter only splits top from bottom; this belongs there
bool rowButton(const char* id, bool chosen, float height, ImGuiSelectableFlags flags = 0, float rounding = Round::Row, float rightInset = 0);

// a project's mark: two letters of its name on a square in a colour of its own
void projectBadge(const std::string& name, float size = 16);
void drawProjectBadge(ImDrawList* draw, ImVec2 min, const std::string& name, float size);

// every file of a project, by git's list when it is a repository (files_view.cpp); blocks
std::vector<std::string> projectFiles(const std::string& host, const std::string& cwd);

// "now", "5m", "2h", "3d"
std::string ago(long long unixSeconds);
// the clock time of a unix time, in this machine's zone
std::tm localTm(time_t when);

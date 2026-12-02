#pragma once

#include "acp_host/agents.hpp"
#include "acp_host/client.hpp"
#include "acp_host/host.hpp"
#include "diff.hpp"
#include "history.hpp"
#include "session_lock.hpp"
#include "trace.hpp"
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <string>
#include <vector>

// one conversation with one agent in one folder, here or on another machine. no ui in
// here: this is the part a remote client will later drive through commands.
struct Item {
    enum class Kind { User, Assistant, Thought, Tool, Plan, Permission, Auth, Info, Error, TurnChanges };
    Kind kind{};
    std::string text;
    std::vector<std::string> files; // User: what was attached, by name
    // Tool
    std::string toolId, toolTitle, toolStatus, toolOutput;
    struct Change { // a file the tool edited
        std::string path;
        std::vector<Diff::Line> lines;
        int added = 0, removed = 0;
    };
    std::vector<Change> changes;
    std::string toolPath; // the file the tool is about, under the project; empty = none there
    // Plan
    std::vector<AcpPlanEntry> plan;
    // Permission, Auth: what was asked, and the answer once given
    AcpPermissionRequest permission;
    std::vector<acp::AuthMethod> authMethods;
    bool answered = false;
    std::string choice;
    bool terminalSignIn = false; // a terminal sign-in is open: offer Continue
    bool resumeChoice = false;   // Error: the session could not be resumed; offer to try again or start over
    std::string details;         // Error: the rest of what the agent printed, behind "Show details"
    bool loadEarlier = false;    // Info: a button reads more of the transcript
    // TurnChanges: the folder before and after a turn (git trees), and what differs
    std::string treeFrom, treeTo;
    int filesChanged = 0, linesAdded = 0, linesRemoved = 0;
};

// the remembered choices to apply now that these options arrived. they leave `wanted`, as do
// those the agent no longer offers; one whose option is not there yet (effort, before its
// model is set) stays
std::vector<std::pair<std::string, std::string>> dueChoices(const std::vector<acp::ConfigOption>& config,
                                                            std::map<std::string, std::string>& wanted);

// a permission mode that lets the agent do anything unasked (bypass, full access, ...): shown
// as a warning, and never carried over to new threads
bool riskyMode(std::string nameOrValue);

class Thread {
public:
    // host: empty = this machine, else an ssh host (see Ssh::session) and cwd is a folder there
    Thread(std::string cwd, std::string agentId, std::string host = "");

    std::string title;     // first prompt, shortened; then the agent's own, unless renamed
    bool renamed = false;  // the user named it: the agent's title no longer replaces it
    bool archived = false; // out of the list, kept
    long long pinnedAt = 0; // unix ms it was pinned (0 = not): pinned threads head the list, oldest pin first
    std::string cwd;       // absolute, on the host
    std::string root;      // the project's folder when cwd is a worktree of it; else empty
    bool wantWorktree = false; // the first message makes a worktree and works there
    nlohmann::json meta; // a client's own data (dearsql: its connection id), kept with the thread and not read here
    // an http mcp server offered to the agent when its session starts, on this machine only. the token is never saved:
    // a client sends it again (thread.setMcp) after a core restart
    struct Mcp {
        std::string url, name, token;
    } mcp;
    std::string sessionId; // the agent's id for this conversation: what a restart resumes
    long long updatedAt = 0; // unix seconds of the last prompt or reply
    long long ownWriteAt = 0; // the same, for this app only: the agent's transcript was last written by it, not by a terminal
    const std::string agentId;
    const std::string host;
    std::vector<Item> items;
    struct Queued {
        std::string text;
        std::vector<std::string> files;
        long long at = 0; // when it was queued (ms since start): the trace says how long it waited
        nlohmann::json extra; // blocks after the text and files
    };
    std::vector<Queued> queue; // sent one by one as turns end
    std::string terminalCommand;    // a sign-in to run in this thread's terminal: taken by the app
    // the window's watch on a sign-in it typed into the terminal: the command (to retry), whether its end marker is awaited, its exit code
    std::string signInCommand;
    bool signInWatch = false;
    int signInExit = 0;
    std::vector<acp::ConfigOption> config; // model, mode, ... as the agent offers them
    // a new thread starts with what was last picked for its agent: option id -> value, applied
    // as the options arrive. `picked` is what the user chose here, taken by the app to remember
    std::map<std::string, std::string> wanted, picked;
    // what each agent offered the last time (host + "|" + agent id): a new thread shows it at once, the real options replace it
    static std::map<std::string, std::vector<acp::ConfigOption>>& optionCache();
    void seedConfig(); // config from the cache, with `wanted` laid over it
    std::vector<AcpCommand> commands;      // its slash commands
    long long contextUsed = 0, contextSize = 0; // tokens, as the agent last reported
    double cost = -1;                           // of the session so far; -1 = not reported
    // other conversations the agent holds for this folder (started elsewhere, e.g. in a
    // terminal); asked once when the session opens. taken by the app, which lists them
    std::vector<acp::SessionInfo> found;

    // a mirror: the thread is run by a core elsewhere (docs/core.md). its fields are filled from the
    // core's events and every action is a call; no agent starts here
    class Link {
    public:
        virtual ~Link() = default;
        virtual void call(const std::string& thread, const std::string& method, nlohmann::json params) = 0;
    };
    void attach(Link* link, std::string id) {
        link_ = link;
        linkId_ = std::move(id);
    }
    [[nodiscard]] bool mirrored() const { return link_ != nullptr; }
    void applyRecord(const nlohmann::json& record);                  // fields from the core's record or a diff of it
    void applyItems(size_t from, std::vector<Item> items);           // the transcript from `from` on
    // changes the user makes to the list entry: here, and on the core when mirrored
    void rename(const std::string& to);
    void setPinned(bool on);
    void setArchived(bool on);
    void markRead();
    void dropQueued(size_t index);
    void setWorktree(bool on);
    void requestRemove();         // mirrored: the core removes it and tells every window

    // the project this belongs to: its folder, also when the work happens in a worktree
    [[nodiscard]] const std::string& projectDir() const {
        return root.empty() ? cwd : root;
    }
    void poll(); // once per frame
    // shown for the first time: start the agent, so its settings (model, mode) are there
    // before the first message and a saved thread replays its history
    void open();
    // its agent is needed now (the model picker, the slash commands): started if it is not
    void wake();
    // a thread whose agent went down with its ssh connection, with the host reachable again: the window starts the agent so the
    // resume (seconds on a long transcript) is over before the next message, not after it
    [[nodiscard]] bool wantsReconnect() const;
    // after a failed resume: the same session again, or a new one in its place
    void retryResume();
    void startOver();
    // an idle agent is stopped and its history dropped, so the
    // conversation is free for the agent's cli and comes back fresh when opened again
    void release();
    // a new mcp server: an idle agent that has the old one is stopped, so the next message starts it with this one
    // (and resumes the session). false while a turn or a question holds the old one: call again once idle
    bool setMcp(Mcp server);
    long long leftAt = 0; // when it was last left, to keep the latest idle agents running
    bool errored = false; // the last turn or start ended in an error: shown in the list until the next message
    bool unread = false; // a turn ended and the thread has not been looked at since
    [[nodiscard]] bool hasAgent() const {
        return link_ ? view_.agentOn : acp_ != nullptr;
    }
    // another client (the agent's cli) is writing this conversation on this machine: shown
    // live from its transcript, read only, until it has been quiet for a while
    // read only while the other client wrote recently; followed (not read only) while it is
    // quiet, so it is noticed when the user carries on there
    [[nodiscard]] bool watching() const {
        return link_ ? view_.watching : watching_ && live_;
    }
    // files: local paths. on this machine images go along as pictures, other files as links; on a
    // host every file goes as a link to its copy there
    // extra: more acp content blocks (a client's resource blocks), sent after the text and files
    void send(const std::string& text, const std::vector<std::string>& files = {}, const nlohmann::json& extra = nullptr);
    // files already copied to the host (local path -> path there), for the next send
    void preUploaded(const std::map<std::string, std::string>& remote) {
        uploaded_.remote.insert(remote.begin(), remote.end());
    }
    void cancel(const char* by = "user"); // `by` goes to the trace: who asked
    // a queued message goes ahead of the rest right away: the running turn is stopped for it
    void sendNow(size_t queued);
    void setConfig(const std::string& id, const std::string& value);
    void answerPermission(Item& item, const AcpPermissionOption& option);
    void signIn(Item& item, const acp::AuthMethod& method);
    void continueAfterTerminalSignIn(Item& item);

    [[nodiscard]] bool starting() const;    // the agent is coming up: no session yet
    [[nodiscard]] std::string startStep() const; // which part of coming up it is on
    [[nodiscard]] bool reconnecting() const { return link_ ? view_.reconnecting : acp_ && keepHistory_ && replaying_; } // restarting under what is on screen
    // a remote thread with nothing to show yet: its transcript is on its way
    [[nodiscard]] bool loadingHistory() const { return link_ ? view_.loadingHistory : items.empty() && !host.empty() && (tailOp_.isRunning() || connectOp_.isRunning() || (acp_ && replaying_)); }
    [[nodiscard]] bool refreshing() const { return tailCached_ && tailOp_.isRunning(); } // the cache is shown, the host is asked
    [[nodiscard]] double loadingMs() const { return tailAt_ > 0 ? trace::nowMs() - tailAt_ : 0; }
    [[nodiscard]] bool busy() const;       // a turn is running, or waits for the session
    [[nodiscard]] bool needsAnswer() const; // an unanswered permission or sign-in
    [[nodiscard]] bool newSession() const { // started new: its session id is not a saved conversation
        return link_ ? view_.newSession : newSession_;
    }
    [[nodiscard]] bool replaying() const { // a saved conversation is coming back in
        return link_ ? view_.replaying : replaying_;
    }
    [[nodiscard]] int revision() const {    // bumps when items change: scroll to the end
        return revision_;
    }
    // true once after title, cwd or sessionId changed: time to save
    // what crossed the wire to the agent; empty before it starts. count rises with every line
    std::vector<AcpClient::WireLine> wire(size_t& count) const {
        count = 0;
        return acp_ ? acp_->wire(count) : std::vector<AcpClient::WireLine>{};
    }
    bool takeChanged() {
        return std::exchange(changed_, false);
    }

private:
    bool ensureStarted();
public:
    // an agent that went away with the connection starts again under what is on screen
    void resumeIfDropped() {
        if (!host.empty() && keepHistory_ && !hasAgent() && !sessionId.empty()) {
            ensureStarted();
        }
    }
private:
    Item* findTool(const std::string& id);
    // a path the agent named, as the project sees it; unchanged when outside it
    [[nodiscard]] std::string underProject(std::string path) const;
    void add(Item item);

    std::unique_ptr<AcpClient> acp_;
    void retireAgent(); // drop the agent: its process and threads are stopped off the ui thread
    std::string heldUser_; // sent while history replays: shown after it, where it belongs
    bool replaying_ = false;
    std::map<std::string, std::string> pending_; // picked before the session was ready: sent when it is
    bool newSession_ = false; // the agent was started without a saved session
    long long ownSavedAt_ = 0;
    bool queued_ = false; // a prompt waits for the session
    bool signedIn_ = false; // a terminal sign-in finished: say so once the session is up
    // a remote host is reached off the ui thread: the result is the error, empty when
    // connected. what was sent meanwhile waits in heldPrompt_
    AcpHost::AsyncOp<std::string> connectOp_;
    std::string heldPrompt_;
    // files for a remote thread go to the host off the ui thread; the message waits for them
    struct Uploaded {
        std::map<std::string, std::string> remote; // local path -> path on the host
        std::map<std::string, std::string> failed; // local path -> why not
        std::string before;                        // the folder before the turn (a git tree), read on the host
        bool snapped = false;
    };
    AcpHost::AsyncOp<Uploaded> uploadOp_;
    // what a remote turn changed, measured off the ui thread
    AcpHost::AsyncOp<std::optional<Item>> changesOp_;
    AcpHost::AsyncOp<std::string> snapOp_; // the folder before a local turn, read off the ui thread
    AcpHost::AsyncOp<History::Tail> tailOp_; // a remote thread's transcript end, read over ssh while the agent is not started yet
    History::Tail tailHave_;                  // what the local cache held
    bool tailCached_ = false;                 // the cache was shown: the answer only appends or replaces
    size_t tailItems_ = 0;                    // how many items the tail made
    double tailAt_ = 0;                       // when the read began (ms)
    void showTail(const std::string& text, bool older);
    bool tailTried_ = false;
    std::string uploadText_;
    nlohmann::json uploadExtra_, heldExtra_;
    std::vector<std::string> uploadFiles_;
    bool uploadDropped_ = false; // stopped meanwhile: the message is not sent
    Uploaded uploaded_;          // answers for the re-entered send()
    bool sendNow_ = false; // the turn was stopped for a queued message: the queue moves on
    Queued steerPending_;     // "send now" handed to the agent as a steer: asked again as a stop when it cannot take it
    bool steering_ = false;
    bool bunTried_ = false; // the managed bun was asked for once
    bool registryTried_ = false; // the agent's registry binary was asked for once
    std::string turnBefore_; // the folder as the running turn found it (a git tree); empty: not a repository
    bool watching_ = false; // following the transcript
    bool live_ = false;     // and it was written recently
    size_t tailBytes_ = 4 * 1024 * 1024; // how much of the end of a transcript is read at first; "load earlier" grows it
    bool earlierWanted_ = false;
    bool keepHistory_ = false; // the transcript is on screen: the agent's replay of it is dropped
    bool reconnectWanted_ = false; // the agent was lost with the connection: start it again once the host answers
    bool flushPending_ = false; // a turn ended while something else held the queue: it goes as soon as that is over
    std::unique_ptr<SessionLock> sessionLock_; // held while this thread's agent lives: one agent per session id on a machine
    double traceStartedAt_ = 0, traceSentAt_ = 0; // trace.hpp: when the agent was launched, when the turn began
    bool emptyNoted_ = false; // the "nothing to show" line was added
    [[nodiscard]] bool writtenElsewhere() const; // the transcript was written lately, and not by this app
    void leaveWatch();                           // carry on here: the agent starts, the transcript stays
public:
    [[nodiscard]] bool following() const { // the transcript is on screen, no agent yet
        return link_ ? view_.following : watching_;
    }
    void loadEarlier() { // from the view: done in poll(), not while the items are drawn
        if (link_) {
            link_->call(linkId_, "thread.loadEarlier", {});
            return;
        }
        earlierWanted_ = true;
    }
private:
    std::string watchPath_; // the transcript followed
    size_t watchOffset_ = 0;
    bool catchingUp_ = false; // the last read was a full one: there is more
    long long watchCheckMs_ = 0;
    long long cancelAtMs_ = 0; // the user stopped a turn: an exit just after is that
    bool watch(); // start following the transcript; false when there is none
    void follow(); // what the followed transcript gained since the last look
    // while this app's agent sits idle: the transcript growing means another client writes it
    size_t idleSize_ = 0;
    long long idleSinceMs_ = 0, idleCheckMs_ = 0;
    void noticeElsewhere();
    std::vector<std::string> heldFiles_;
    bool changed_ = false;
    Link* link_ = nullptr; // set: a mirror
    std::string linkId_;
    long long wakeAt_ = 0;
    struct View { // what a mirror cannot work out for itself
        bool busy = false, starting = false, replaying = false, agentOn = false, following = false, watching = false, newSession = false,
             reconnecting = false, loadingHistory = false;
        std::string startStep;
    } view_;
    int revision_ = 0;
};

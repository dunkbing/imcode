// a Thread against acpp's echo agent, without a window: one turn fills the transcript
#include "../src/store.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2; // path of acp-echo-agent
    }
    setenv("IMCODE_AGENT_CMD", argv[1], 1);
    Thread t(".", "claude-code");
    t.send("one two");
    t.send("three"); // while the first turn starts: queued, sent when it ends
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        t.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while ((t.busy() || !t.queue.empty()) && std::chrono::steady_clock::now() < deadline);
    t.poll();

    const bool ok = !t.busy() && t.title == "one two" && t.items.size() == 4 && t.items[2].text == "three" && t.items[3].text == "three " &&
                    t.items[0].kind == Item::Kind::User && t.items[0].text == "one two" &&
                    t.items[1].kind == Item::Kind::Assistant && t.items[1].text == "one two ";
    // send now: the running turn is stopped and the picked message goes before the other
    Thread u(".", "claude-code");
    u.send("a b c d e f g h i j k l m n o p q r s t u v w x y z a b c d e f g h i j k l m n o p q r s t u v w x y z");
    const auto wait = [&](auto done) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done() && std::chrono::steady_clock::now() < until) {
            u.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    wait([&] { return u.items.size() >= 2; }); // the reply has begun
    u.send("first");
    u.send("second");
    u.sendNow(1);
    wait([&] { return !u.busy() && u.queue.empty(); });
    u.poll();
    const bool sentNow = u.items.size() == 6 && u.items[1].text.size() < 100 && // the long reply was cut short
                         u.items[2].text == "second" && u.items[4].text == "first";
    if (!sentNow) {
        std::printf("FAILED: send now, items=%zu\n", u.items.size());
        return 1;
    }
    // an agent that takes steering: send now injects into the running turn, no stop, one turn end
    setenv("ECHO_STEERING", "1", 1);
    Thread sv(".", "claude-code");
    sv.send("a b c d e f g h i j k l m n o p q r s t u v w x y z a b c d e f g h i j k l m n o p q r s t u v w x y z");
    const auto waitV = [&](auto done) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done() && std::chrono::steady_clock::now() < until) {
            sv.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    waitV([&] { return sv.items.size() >= 2; });
    sv.send("steer me");
    sv.sendNow(0);
    waitV([&] { return !sv.busy() && sv.queue.empty(); });
    sv.poll();
    unsetenv("ECHO_STEERING");
    const bool steered = sv.items.size() == 4 && sv.items[1].text.size() < 100 && sv.items[2].kind == Item::Kind::User &&
                         sv.items[2].text == "steer me" && sv.items[3].text == "steer me ";
    if (!steered) {
        std::printf("FAILED: steering, items=%zu\n", sv.items.size());
        for (const auto& i : sv.items) {
            std::printf("  %d %.40s\n", static_cast<int>(i.kind), i.text.c_str());
        }
        return 1;
    }
    // a message queued while the connection was dead: the agent resumes with no prompt, no turn ends, and it still goes, once
    {
        Thread r(".", "claude-code");
        r.queue.push_back({"after reconnect", {}});
        r.wake();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((r.busy() || !r.queue.empty() || r.items.size() < 2) && std::chrono::steady_clock::now() < until) {
            r.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        for (int i = 0; i < 20; ++i) { // a duplicate would show up now
            r.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!r.queue.empty() || r.items.size() != 2 || r.items[0].text != "after reconnect") {
            std::printf("FAILED: queued message after reconnect, queue=%zu items=%zu\n", r.queue.size(), r.items.size());
            return 1;
        }
    }
    // the core's part and this device's go to their own files, and load puts them back together
    {
        const auto dir = std::filesystem::temp_directory_path() / "imcode-store-split-test";
        std::filesystem::remove_all(dir);
        Store::Data split;
        split.onboarded = true;
        split.theme = "light";
        split.window = {800, 600, 1, 2};
        split.agents = {"codex"};
        split.threads.push_back(std::make_unique<Thread>("/x", "codex"));
        split.threads.back()->title = "t";
        Store::saveState(dir, split);
        Store::saveSettings(dir, split);
        const Store::Data again = Store::load(dir);
        const bool kept = again.onboarded && again.theme == "light" && again.threads.size() == 1 && again.agents == std::vector<std::string>{"codex"} &&
                          Store::loadWindow(dir).size() == 4;
        std::ifstream state(dir / "state.json");
        const std::string stateText((std::istreambuf_iterator<char>(state)), {});
        std::filesystem::remove_all(dir);
        if (!kept || stateText.find("theme") != std::string::npos) {
            std::printf("FAILED: store split kept=%d\n", kept);
            return 1;
        }
    }
    // the list survives a save and a load; the echo agent gave the session an id
    const auto file = std::filesystem::temp_directory_path() / "imcode-threads-test";
    Store::Data saved;
    saved.projects.push_back({"", "/empty"});
    saved.threads.push_back(std::make_unique<Thread>("/x", "codex", "me@box"));
    saved.threads.back()->title = "t";
    saved.threads.back()->sessionId = t.sessionId;
    saved.threads.back()->pinnedAt = 77;
    Store::save(file, saved);
    const Store::Data loaded = Store::load(file);
    std::filesystem::remove_all(file);
    const bool stored =
        !t.sessionId.empty() && loaded.threads.size() == 1 && loaded.threads[0]->cwd == "/x" &&
        loaded.threads[0]->agentId == "codex" && loaded.threads[0]->host == "me@box" &&
        loaded.threads[0]->title == "t" && loaded.threads[0]->sessionId == t.sessionId && loaded.threads[0]->pinnedAt == 77 &&
        loaded.projects == std::vector<Store::Project>{{"", "/empty"}, {"me@box", "/x"}};
    // remembered choices: applied when offered and different, dropped when not offered, kept
    // while their option has not arrived
    std::map<std::string, std::string> wanted{{"model", "big"}, {"mode", "gone"}, {"effort", "high"}, {"same", "a"}};
    wanted["mode"] = "bypassPermissions"; // remembered by an older build
    std::vector<acp::ConfigOption> offered(3);
    offered[0].id = "model";
    offered[0].currentValue = "small";
    offered[0].options = {{.value = "small"}, {.value = "big"}};
    offered[1].id = "mode";
    offered[1].currentValue = "ask";
    offered[1].category = "mode";
    offered[1].options = {{.value = "ask"}, {.value = "bypassPermissions"}};
    offered[2].id = "same";
    offered[2].currentValue = "a";
    offered[2].options = {{.value = "a"}};
    const auto due = dueChoices(offered, wanted);
    const bool remembered = due == std::vector<std::pair<std::string, std::string>>{{"model", "big"}} &&
                            wanted == std::map<std::string, std::string>{{"effort", "high"}};
    if (!remembered) {
        std::printf("FAILED: remembered choices: %zu due, %zu left\n", due.size(), wanted.size());
        return 1;
    }
    // a mode that allows everything stays with its thread
    Thread v(".", "claude-code");
    v.config.resize(1);
    v.config[0].id = "mode";
    v.config[0].category = "mode";
    v.setConfig("mode", "bypassPermissions");
    v.setConfig("model", "big");
    if (v.picked != std::map<std::string, std::string>{{"model", "big"}} || !riskyMode("Full access") || riskyMode("Auto")) {
        std::printf("FAILED: risky mode remembered\n");
        return 1;
    }
    if (!ok || !stored) {
        std::printf("FAILED: busy=%d items=%zu stored=%d\n", t.busy(), t.items.size(), stored);
        for (const auto& item : t.items) {
            std::printf("  %d: %s\n", static_cast<int>(item.kind), item.text.c_str());
        }
        return 1;
    }
    // a remote thread opens from its cache in the first frame, then the slow host's answer is appended
    {
        const auto cache = std::filesystem::temp_directory_path() / "imcode-thread-cache";
        std::filesystem::remove_all(cache);
        History::setCacheDir(cache);
        const auto row = [](const char* text) { return std::string(R"({"type":"user","message":{"role":"user","content":")") + text + "\"}}\n"; };
        const std::string alpha = row("alpha"), beta = row("beta");
        History::setRunner([&](const std::string&, const std::string&) { return std::to_string(alpha.size()) + "\n" + alpha; });
        History::refreshTail("far", "claude-code", "/srv/app", "s7", {}, 4096); // an earlier visit
        History::setRunner([&](const std::string&, const std::string&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400)); // a slow link
            return std::to_string(alpha.size() + beta.size()) + "\n" + beta;
        });
        Thread r("/srv/app", "claude-code", "far");
        r.sessionId = "s7";
        r.open();
        const bool first = r.items.size() == 1 && r.items[0].text == "alpha" && r.refreshing(); // before any poll
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (r.items.size() < 2 && std::chrono::steady_clock::now() < until) {
            r.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool then = r.items.size() >= 2 && r.items[1].text == "beta";
        History::setRunner(nullptr);
        History::setCacheDir({});
        std::filesystem::remove_all(cache);
        if (!first || !then) {
            std::printf("FAILED: remote cache first=%d then=%d items=%zu\n", first, then, r.items.size());
            return 1;
        }
    }
    { // identity is (host, session): two records of one session load as one, keeping the pin
        const auto dir = std::filesystem::temp_directory_path() / "imcode-dedupe-test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "state.json") << R"({"threads":[
            {"cwd":"/p","agent":"claude-code","host":"","title":"mid","session":"s1","pinned":50,"updated":10},
            {"cwd":"/p","agent":"claude-code","host":"","title":"mid","session":"s1","updated":99,"own":7},
            {"cwd":"/p","agent":"claude-code","host":"m","title":"mid","session":"s1","updated":5}]})";
        const Store::Data loaded = Store::load(dir);
        std::filesystem::remove_all(dir);
        if (loaded.threads.size() != 2 || loaded.threads[0]->pinnedAt != 50 || loaded.threads[0]->updatedAt != 99 || loaded.threads[0]->ownWriteAt != 7) {
            std::printf("FAILED: dedupe on load, threads=%zu\n", loaded.threads.size());
            return 1;
        }
    }
    std::printf("ok\n");
    return 0;
}

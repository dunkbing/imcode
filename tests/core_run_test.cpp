// the Core around real Threads, in process, against acpp's echo agent: a client mirrors a turn
// from events, another resumes, a repeated request acts once, a stale answer is refused
#include "../src/core.hpp"
#include "../src/core_client.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using json = nlohmann::json;

static int failed = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);      \
            ++failed;                                                  \
        }                                                              \
    } while (0)

static json rpc(Core& core, Core::ClientId c, const char* method, json params = json::object(), int id = 1) {
    return json::parse(core.handle(c, json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump()));
}

// applies what the core queued for the client to its mirror
static void pump(Core& core, Core::ClientId c, CoreLog::Mirror& m) {
    for (const auto& line : core.drain(c)) {
        const json n = json::parse(line);
        if (n["method"] == "event") {
            const auto& p = n["params"];
            CHECK(m.apply({p["seq"].get<uint64_t>(), p["thread"], p["type"], p["data"]}));
        }
    }
}

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2; // path of acp-echo-agent
    }
    setenv("IMCODE_AGENT_CMD", argv[1], 1);
    Store::Data data;
    data.threads.push_back(std::make_unique<Thread>(".", "claude-code"));
    Core core(data, "inst1");
    const auto a = core.connect();

    CHECK(rpc(core, a, "hello", {{"min", 2}, {"max", 3}}).contains("error"));
    CHECK(rpc(core, a, "hello", {{"min", 1}, {"max", 1}})["result"]["generation"] == 1);
    const json sub = rpc(core, a, "subscribe")["result"];
    CHECK(sub["threads"].size() == 1 && sub["instance"] == "inst1");
    CoreLog::Mirror mirror;
    for (const auto& t : sub["threads"]) {
        mirror.snapshot(t["id"], t["record"], t["items"].get<std::vector<json>>(), t["seq"]);
    }

    // send twice with one request id: the second is the same answer and does nothing
    const std::string tid = sub["threads"][0]["id"];
    CHECK(!rpc(core, a, "thread.send", {{"thread", tid}, {"text", "one two"}, {"request", "r1"}}).contains("error"));
    CHECK(!rpc(core, a, "thread.send", {{"thread", tid}, {"text", "one two"}, {"request", "r1"}}, 2).contains("error"));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    CoreLog::Mirror atMid; // what a client held when it went away
    uint64_t midSeq = 0;
    do {
        core.poll();
        pump(core, a, mirror);
        if (midSeq == 0 && mirror.threads[tid].items.size() >= 1) { // a client that went away here
            midSeq = mirror.threads[tid].seq;
            atMid = mirror;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while ((data.threads[0]->busy() || mirror.threads[tid].items.size() < 2) && std::chrono::steady_clock::now() < deadline);
    core.poll();
    pump(core, a, mirror);
    const auto& items = mirror.threads[tid].items;
    CHECK(items.size() == 2 && items[0]["text"] == "one two" && items[1]["text"] == "one two "); // sent once
    CHECK(mirror.threads[tid].record["title"] == "one two" && mirror.threads[tid].record["busy"] == false);
    CHECK(items.size() == data.threads[0]->items.size());
    CHECK(core.takeChanged());

    // a second client resumes from where it was: only events, no snapshot, and the same transcript
    const auto b = core.connect();
    const json resumed = rpc(core, b, "subscribe", {{"instance", "inst1"}, {"resume", {{tid, midSeq}}}})["result"];
    CHECK(resumed["threads"][0].contains("events") && !resumed["threads"][0].contains("items"));
    for (const auto& e : resumed["threads"][0]["events"]) {
        CHECK(atMid.apply({e["seq"], tid, e["type"], e["data"]}));
    }
    CHECK(atMid.threads[tid].items == mirror.threads[tid].items && atMid.threads[tid].seq == mirror.threads[tid].seq);
    // another instance id (a restarted core): a snapshot of the thread instead
    const json other = rpc(core, b, "subscribe", {{"instance", "older"}, {"resume", {{tid, midSeq}}}})["result"];
    CHECK(other["threads"][0].contains("items") && other["threads"][0]["items"].size() == 2);

    // answers: no prompt at index 0, so it is stale; an unknown method and thread are errors
    const json stale = rpc(core, a, "permission.answer", {{"thread", tid}, {"index", 0}, {"option", "x"}, {"prompt", "1"}});
    CHECK(stale["error"]["data"]["kind"] == "stale");
    CHECK(rpc(core, a, "nope", {{"thread", tid}})["error"]["data"]["kind"] == "unknown_method");
    CHECK(rpc(core, a, "thread.cancel", {{"thread", "t99"}})["error"]["data"]["kind"] == "not_found");

    // a thread made through the core is in the list and in the projects
    const json made = rpc(core, a, "thread.create", {{"cwd", "/tmp"}, {"agent", "codex"}})["result"];
    CHECK(made["thread"] == "t2" && data.threads.size() == 2);
    core.poll();
    const auto lines = core.drain(a);
    CHECK(std::ranges::any_of(lines, [](const std::string& l) { return l.find("\"created\"") != std::string::npos; }));
    CHECK(rpc(core, a, "thread.archive", {{"thread", "t2"}})["result"].is_object() && data.threads[1]->archived);

    // the calls a window needs: create with details, read mark, queue, state, leave, remove
    const json c3 = rpc(core, a, "thread.create", {{"cwd", "/tmp/x"}, {"agent", "codex"}, {"title", "Imported"}, {"session", "s9"}, {"worktree", true}})["result"];
    CHECK(c3["thread"] == "t3" && data.threads[2]->title == "Imported" && data.threads[2]->sessionId == "s9" && data.threads[2]->wantWorktree);
    data.threads[2]->unread = true;
    CHECK(rpc(core, a, "thread.read", {{"thread", "t3"}})["result"].is_object() && !data.threads[2]->unread);
    data.threads[2]->queue = {{"a", {}}, {"b", {}}};
    CHECK(rpc(core, a, "thread.dropQueued", {{"thread", "t3"}, {"index", 0}})["result"].is_object() && data.threads[2]->queue.size() == 1 && data.threads[2]->queue[0].text == "b");
    CHECK(rpc(core, a, "state.set", {{"machines", {"h1"}}, {"importAsked", {"h1"}}})["result"].is_object() && data.machines == std::vector<std::string>{"h1"});
    CHECK(rpc(core, b, "subscribe")["result"]["state"]["machines"][0] == "h1");
    core.poll();
    core.drain(b);
    CHECK(rpc(core, a, "state.set", {{"machines", json::array()}})["result"].is_object());
    CHECK(std::ranges::any_of(core.drain(b), [](const std::string& l) { return l.find("\"state\"") != std::string::npos; }));
    CHECK(rpc(core, a, "thread.remove", {{"thread", "t3"}})["result"].is_object() && data.threads.size() == 2);
    CHECK(std::ranges::any_of(core.drain(a), [](const std::string& l) { return l.find("\"removed\"") != std::string::npos; }));
    CHECK(rpc(core, a, "thread.cancel", {{"thread", "t3"}})["error"]["data"]["kind"] == "not_found");
    const json again = rpc(core, b, "subscribe")["result"];
    CHECK(again["threads"].size() == 2 && again["threads"][0]["id"] == "t1" && again["threads"][1]["id"] == "t2");

    // a client's thread (dearsql): its meta kept as given, an mcp server held in the core, and its own blocks after the text
    const json meta{{"connection", 7}};
    const std::string dq = rpc(core, a, "thread.create", {{"cwd", "."}, {"agent", "claude-code"}, {"meta", meta},
                                                          {"mcp", {{"url", "http://127.0.0.1:1/mcp"}, {"name", "dearsql"}, {"token", "secret"}}}})["result"]["thread"];
    Thread& dt = *data.threads.back();
    CHECK(dt.meta == meta && dt.mcp.url == "http://127.0.0.1:1/mcp" && dt.mcp.token == "secret");
    const json resource{{"type", "resource"}, {"resource", {{"uri", "dearsql://t/users"}, {"mimeType", "text/plain"}, {"text", "users"}}}};
    CHECK(!rpc(core, a, "thread.send", {{"thread", dq}, {"text", "about "}, {"blocks", json::array({resource})}}).contains("error"));
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
         (dt.busy() || dt.items.size() < 2) && std::chrono::steady_clock::now() < until;) {
        core.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(dt.items.size() == 2 && dt.items[1].text.find("users") != std::string::npos); // the echo agent read the resource block
    const json listed = rpc(core, b, "subscribe")["result"]["threads"].back()["record"];
    CHECK(listed["meta"] == meta && listed["mcp"] == true && listed.dump().find("secret") == std::string::npos); // the token never leaves
    CHECK(rpc(core, a, "thread.setMeta", {{"thread", dq}, {"meta", {{"connection", 8}}}})["result"].is_object() && dt.meta["connection"] == 8);
    // a new server (the client restarted): the idle agent holding the old token is stopped, the next message starts one again
    CHECK(dt.hasAgent());
    CHECK(rpc(core, a, "thread.setMcp", {{"thread", dq}, {"url", "http://127.0.0.1:2/mcp"}, {"token", "t2"}})["result"]["applied"] == true);
    CHECK(dt.mcp.token == "t2" && !dt.hasAgent());
    CHECK(rpc(core, a, "thread.setMcp", {{"thread", dq}, {"url", "http://127.0.0.1:2/mcp"}, {"token", "t2"}})["result"]["applied"] == true); // the same: nothing to do
    CHECK(!rpc(core, a, "thread.send", {{"thread", dq}, {"text", "again"}}).contains("error"));
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
         (dt.busy() || dt.items.empty() || dt.items.back().text.find("again") == std::string::npos || dt.items.back().kind != Item::Kind::Assistant) &&
         std::chrono::steady_clock::now() < until;) {
        core.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(dt.hasAgent() && dt.items.back().kind == Item::Kind::Assistant && dt.items.back().text.find("again") != std::string::npos);
    CHECK(rpc(core, a, "thread.remove", {{"thread", dq}})["result"].is_object());
    core.poll();
    core.drain(a);
    core.drain(b);

    // a window's end: mirror Threads from the events, actions as calls, a reconnect catches up
    Store::Data win;
    const auto wc = core.connect();
    CoreClient client(win, [&](const std::string& line) {
        const std::string reply = core.handle(wc, line);
        if (!reply.empty()) {
            client.feed(reply);
        }
    });
    auto settle = [&] {
        core.poll();
        for (const auto& l : core.drain(wc)) {
            client.feed(l);
        }
    };
    int created = 0, removed = 0;
    client.onCreated = [&](Thread&) { ++created; };
    client.onRemoved = [&](Thread&) { ++removed; };
    client.start();
    CHECK(client.ready() && win.threads.size() == 2 && win.threads[0]->mirrored() && win.threads[1]->agentId == "codex");
    CHECK(win.threads[0]->items.size() == 2 && win.threads[0]->title == "one two" && !win.threads[0]->busy() && win.threads[1]->archived);
    win.threads[0]->send("again");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        settle();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while ((win.threads[0]->busy() || win.threads[0]->items.size() < 4) && std::chrono::steady_clock::now() < until);
    settle();
    CHECK(win.threads[0]->items.size() == 4 && win.threads[0]->items.size() == data.threads[0]->items.size() && win.threads[0]->items[2].text == "again");
    win.threads[0]->rename("Named");
    settle();
    CHECK(data.threads[0]->title == "Named" && data.threads[0]->renamed);
    win.threads[0]->setPinned(true);
    win.threads[0]->setArchived(true);
    CHECK(data.threads[0]->archived && data.threads[0]->pinnedAt == 0);
    Thread* fresh = nullptr;
    client.create({{"cwd", "/tmp/y"}, {"agent", "codex"}}, [&](Thread& t) { fresh = &t; });
    settle();
    CHECK(fresh && win.threads.size() == 3 && win.threads.back().get() == fresh && fresh->cwd == "/tmp/y" && data.threads.size() == 3);
    // the link drops, the core changes, the window comes back with only what it missed
    client.lost();
    data.threads[1]->rename("Meanwhile");
    settle();
    for (const auto& l : core.drain(wc)) {
        (void)l; // not delivered: the link was down
    }
    client.start();
    CHECK(client.ready() && win.threads[1]->title == "Meanwhile");
    client.call("t2", "thread.remove", {});
    settle();
    CHECK(removed == 1 && win.threads.size() == 2 && data.threads.size() == 2);

    // a machine's core lists a session the local core already holds for that host: the window shows it once
    const std::string dupId = rpc(core, a, "thread.create", {{"cwd", "/home/u/p"}, {"agent", "codex"}, {"host", "u@m"}, {"session", "dup1"}, {"title", "hello"}})["result"]["thread"];
    rpc(core, a, "thread.pin", {{"thread", dupId}});
    settle();
    CHECK(win.threads.size() == 3 && data.threads.size() == 3);
    Store::Data machineData;
    auto machineThread = std::make_unique<Thread>("/home/u/p", "codex");
    machineThread->title = "hello";
    machineThread->sessionId = "dup1";
    machineData.threads.push_back(std::move(machineThread));
    Core machineCore(machineData, "inst2");
    const auto mc = machineCore.connect();
    CoreClient machine(win, [&](const std::string& line) {
        const std::string reply = machineCore.handle(mc, line);
        if (!reply.empty()) {
            machine.feed(reply);
        }
    });
    machine.setHost("u@m");
    machine.start();
    auto settleBoth = [&] {
        settle();
        machineCore.poll();
        for (const auto& l : machineCore.drain(mc)) {
            machine.feed(l);
        }
    };
    for (int i = 0; i < 3; ++i) {
        settleBoth();
    }
    CHECK(win.threads.size() == 3 && data.threads.size() == 2); // the local core dropped its copy, the machine's row is the one left
    CHECK(std::ranges::count_if(win.threads, [](const auto& t) { return t->sessionId == "dup1"; }) == 1);
    CHECK(std::ranges::any_of(win.threads, [](const auto& t) { return t->sessionId == "dup1" && t->host == "u@m" && t->pinnedAt > 0; }));

    // a stop is asked for, not done: the process saves and leaves
    CHECK(!core.stopRequested());
    CHECK(rpc(core, a, "server.stop")["result"].is_object() && core.stopRequested());

    std::printf(failed ? "core run test: %d failed\n" : "core run test: ok\n", failed);
    return failed ? 1 : 0;
}

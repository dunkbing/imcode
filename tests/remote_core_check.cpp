// manual check against a real ssh host: imcode-remote-core-check <host> <folder on the host>
// puts imcode-core there, starts it, creates a thread in it, drops the link, and finds the thread again
#include "../src/remote_core.hpp"
#include "../src/ssh.hpp"
#include <chrono>
#include <cstdio>
#include <thread>

static bool until(RemoteCore& rc, bool (*cond)(RemoteCore&), int seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < end) {
        rc.poll();
        if (cond(rc)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        return 2;
    }
    const std::string host = argv[1], folder = argv[2];
    Ssh::Error error;
    if (!Ssh::session(host, "", error)) {
        std::printf("ssh: %s\n", error.message.c_str());
        return 1;
    }
    Store::Data data;
    auto rc = std::make_unique<RemoteCore>(host, data);
    if (!until(*rc, [](RemoteCore& r) { return r.ready(); }, 60)) {
        std::printf("not ready: %s\n", rc->note().c_str());
        return 1;
    }
    std::printf("ready\n");
    bool created = false;
    rc->client().create({{"cwd", folder}, {"agent", "claude-code"}, {"host", ""}}, [&](Thread& t) {
        std::printf("created %s on host '%s'\n", t.cwd.c_str(), t.host.c_str());
        created = t.host == host;
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!created && std::chrono::steady_clock::now() < deadline) {
        rc->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!created) {
        std::printf("thread not created\n");
        return 1;
    }
    // a new window: nothing but the host, then the same thread comes back
    rc.reset();
    Store::Data again;
    rc = std::make_unique<RemoteCore>(host, again);
    if (!until(*rc, [](RemoteCore& r) { return r.ready(); }, 60)) {
        std::printf("no redial: %s\n", rc->note().c_str());
        return 1;
    }
    const bool back = again.threads.size() == 1 && again.threads[0]->host == host && again.threads[0]->cwd == folder;
    std::printf("%s: %zu thread(s) after redial\n", back ? "ok" : "FAIL", again.threads.size());
    rc->client().request("server.stop", {});
    for (int i = 0; i < 60 && rc->ready(); ++i) { // the core leaves, and the link closes
        rc->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return back ? 0 : 1;
}

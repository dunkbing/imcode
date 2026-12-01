// a client drops while a turn runs, and a new one finds the turn still going: a real detached imcode-core in a scratch
// folder (started with --start, the way a remote host starts it) against acp-cpp's echo agent.
// usage: imcode-core-drop-check <imcode-core> <acp-echo-agent> <scratch folder>
#include "../src/core_client.hpp"
#include "../src/core_link.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

static int failed = 0;
#define CHECK(cond)                                                 \
    do {                                                            \
        if (!(cond)) {                                              \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);   \
            ++failed;                                               \
        }                                                           \
    } while (0)

static int dial(const std::string& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path.c_str());
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        return -1;
    }
    return fd;
}

// a window: a link and a client over it, polled by hand
struct Window {
    Store::Data data;
    std::unique_ptr<CoreLink> link;
    std::unique_ptr<CoreClient> client;
    explicit Window(int fd) {
        link = std::make_unique<CoreLink>(fd);
        client = std::make_unique<CoreClient>(data, [this](const std::string& line) { link->write(line); });
        client->start();
    }
    void poll() {
        for (const auto& line : link->take()) {
            client->feed(line);
        }
    }
    template <class F>
    bool until(F cond, int seconds) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (std::chrono::steady_clock::now() < end) {
            poll();
            if (cond()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }
};

static std::string textOf(const Thread& t) {
    std::string all;
    for (const auto& item : t.items) {
        all += item.text + "\n";
    }
    return all;
}

static int count(const std::filesystem::path& file, const std::string& needle) {
    std::ifstream in(file);
    int n = 0;
    for (std::string line; std::getline(in, line);) {
        n += line.find(needle) != std::string::npos;
    }
    return n;
}

int main(int argc, char** argv) {
    if (argc != 4) {
        return 2;
    }
    const std::string core = argv[1];
    const std::filesystem::path dir = argv[3];
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    setenv("IMCODE_DATA_DIR", dir.c_str(), 1);
    setenv("IMCODE_AGENT_CMD", argv[2], 1);
    CHECK(std::system((core + " --start").c_str()) == 0);
    const std::string sock = (dir / "core.sock").string();
    int fd = dial(sock);
    CHECK(fd >= 0);
    if (fd < 0) {
        return 1;
    }

    // a long turn: the echo agent says a word every 20 ms
    std::string prompt;
    for (int i = 0; i < 300; ++i) {
        prompt += "w" + std::to_string(i) + " ";
    }
    std::string id;
    {
        Window one(fd);
        CHECK(one.until([&] { return one.client->ready(); }, 10));
        Thread* made = nullptr;
        one.client->create({{"cwd", dir.string()}, {"agent", "claude-code"}, {"host", ""}}, [&](Thread& t) { made = &t; });
        CHECK(one.until([&] { return made != nullptr; }, 10));
        if (!made) {
            return 1;
        }
        made->send(prompt, {});
        CHECK(one.until([&] { return made->busy(); }, 15));
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::printf("dropping the client mid-turn (busy=%d)\n", made->busy());
    } // the link closes here: the client is gone, as if the ssh channel died
    std::this_thread::sleep_for(std::chrono::seconds(8)); // the turn goes on without any client

    fd = dial(sock);
    CHECK(fd >= 0);
    Window two(fd);
    CHECK(two.until([&] { return two.client->ready() && two.data.threads.size() == 1; }, 10));
    CHECK(two.data.threads.size() == 1);
    if (two.data.threads.size() != 1) {
        return 1;
    }
    Thread& t = *two.data.threads[0];
    CHECK(two.until([&] { return textOf(t).find("w299") != std::string::npos; }, 15)); // the words said while nobody listened
    CHECK(two.until([&] { return !t.busy(); }, 20));
    std::printf("reattached: busy=%d, last word seen=%d\n", t.busy(), textOf(t).find("w299") != std::string::npos);
    CHECK(count(dir / "trace.log", "agent.launch") == 1); // one agent for the whole run
    CHECK(count(dir / "trace.log", "agent.exit") == 0);   // none ended, reason=disconnect or any
    CHECK(count(dir / "trace.log", "agent.cancel") == 0); // nothing cancelled it

    // quitting with another client attached, or a turn running, leaves the core up (it goes when it is idle)
    Window three(dial(sock));
    CHECK(three.until([&] { return three.client->ready(); }, 10));
    bool answered = false, stopped = true;
    two.client->request("server.stop", {{"ifIdle", true}}, [&](const nlohmann::json& result, const nlohmann::json&) {
        answered = true;
        stopped = result.value("stopped", true);
    });
    CHECK(two.until([&] { return answered; }, 5));
    CHECK(!stopped);
    CHECK(dial(sock) >= 0);
    std::system((core + " --stop").c_str());
    std::printf(failed ? "core-drop: FAILED\n" : "core-drop: ok\n");
    return failed ? 1 : 0;
}

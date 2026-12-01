// the core's server loop on a scratch folder: one core per folder, a client connects and gets an answer,
// a stale socket file does not stop a start, a stop leaves nothing behind
#include "../src/core_server.hpp"
#include "../src/core_sock.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

static int failed = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);      \
            ++failed;                                                  \
        }                                                              \
    } while (0)

// one request line, the first answer line
static std::string ask(sock::Handle fd, const std::string& request) {
    const std::string out = request + "\n";
    if (sock::sendSome(fd, out.data(), out.size()) < 0) {
        return "";
    }
    std::string got;
    char buf[4096];
    while (got.find('\n') == std::string::npos) {
        const long n = sock::recvSome(fd, buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        got.append(buf, static_cast<size_t>(n));
    }
    return got.substr(0, got.find('\n'));
}

static sock::Handle waitFor(const std::filesystem::path& dir) {
    for (int i = 0; i < 100; ++i) {
        if (const auto fd = CoreServer::attach(dir, false); fd != sock::kBad) {
            return fd;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return sock::kBad;
}

int main() {
    const auto dir = std::filesystem::temp_directory_path() / ("imcode-server-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);

    // a socket file left by a core that died does not stop a start
    { std::ofstream(dir / "core.sock") << "stale"; }
    int firstExit = -1;
    std::thread first([&] { firstExit = CoreServer::run(dir); });
    const sock::Handle fd = waitFor(dir);
    CHECK(fd != sock::kBad);
    if (fd != sock::kBad) {
        const std::string reply = ask(fd, R"({"jsonrpc":"2.0","id":1,"method":"hello","params":{"min":1,"max":1}})");
        CHECK(reply.find("\"generation\":1") != std::string::npos);
        // the lock file holds where the core listens, and stays readable while the core holds it
        std::string where;
        std::ifstream(dir / "core.lock") >> where;
        CHECK(!where.empty());
        // a second core for the same folder leaves quietly, and the first goes on answering
        CHECK(CoreServer::run(dir) == 0);
        CHECK(ask(fd, R"({"jsonrpc":"2.0","id":2,"method":"hello","params":{"min":1,"max":1}})").find("\"generation\":1") != std::string::npos);
        CHECK(CoreServer::clients() == 1);
        sock::closeHandle(fd);
    }

    // a stop: it saves, leaves, and takes its socket file with it
    CHECK(CoreServer::stop(dir) == 0);
    first.join();
    CHECK(firstExit == 0);
    CHECK(!std::filesystem::exists(dir / "core.sock"));
    CHECK(CoreServer::attach(dir, false) == sock::kBad);
    CHECK(CoreServer::stop(dir) == 0); // already stopped is stopped

    // and the folder can have a core again
    int secondExit = -1;
    std::thread second([&] { secondExit = CoreServer::run(dir); });
    const sock::Handle again = waitFor(dir);
    CHECK(again != sock::kBad);
    if (again != sock::kBad) {
        sock::closeHandle(again);
    }
    CHECK(CoreServer::stop(dir) == 0);
    second.join();
    CHECK(secondExit == 0);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf(failed ? "core server test: %d failed\n" : "core server test: ok\n", failed);
    return failed ? 1 : 0;
}

// manual: imcode-forward-check <host> <remote port>: forwards it and holds the port 30 s for curl
#include "../src/ssh.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::puts("usage: imcode-forward-check <host> <port>");
        return 2;
    }
    Ssh::Error failed;
    const auto session = Ssh::session(argv[1], "", failed);
    if (!session) {
        std::printf("no session: %s\n", failed.message.c_str());
        return 1;
    }
    std::string error;
    const int port = session->forward(std::atoi(argv[2]), error);
    std::printf("local port %d %s\n", port, error.c_str());
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return port ? 0 : 1;
}

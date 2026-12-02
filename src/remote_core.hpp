#pragma once

#include "acp_host/host.hpp"
#include "core_client.hpp"
#include "core_link.hpp"
#include <memory>
#include <string>

// a core on another machine (docs/core.md): the app puts imcode-core there once, starts it detached, and
// talks to it over `imcode-core --connect` through its ssh connection. the agents of its threads run on that
// machine, so a dropped connection costs nothing but a redial. poll() once per host-loop pass
class RemoteCore {
public:
    RemoteCore(std::string host, Store::Data& data);
    ~RemoteCore();
    void poll();
    [[nodiscard]] bool ready() const { return client_.ready(); }
    // false: this machine cannot have one (no build for it); the threads there run from this machine as before
    [[nodiscard]] bool possible() const { return !unsupported_; }
    [[nodiscard]] const std::string& note() const { return note_; }
    [[nodiscard]] const std::string& host() const { return host_; }
    CoreClient& client() { return client_; }

private:
    struct Opened {
        std::unique_ptr<acp::Transport> channel;
        std::string error;
        bool unsupported = false;
        std::string binary; // the file name of the core put there: what a running core's hello is compared with
    };
    static Opened open(const std::string& host); // blocks: the machine's system, the install, the start
    void opened(Opened result);

    std::string host_;
    Store::Data& data_;
    CoreClient client_;
    std::unique_ptr<CoreLink> link_;
    AcpHost::AsyncOp<Opened> op_;
    std::string note_;
    std::string expected_; // the core binary of this build, as installed on the host
    bool versionChecked_ = false;
    bool unsupported_ = false;
    long long retryAt_ = 0, backoffMs_ = 2000;
};

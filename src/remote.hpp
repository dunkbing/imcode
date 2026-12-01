#pragma once

#include "acp_host/agents.hpp"
#include <string>
#include <vector>

namespace Remote {

    // what the remote shell is asked to run: the agent in `dir`, with the PATH of the
    // remote login shell. empty when the agent has neither an npm package nor a command
    // (registry-only binaries). extraArgs follow the agent's own, as a sign-in adds its flags
    std::string agentCommand(const AcpAgentDef& def, const std::string& dir, const std::vector<std::string>& extraArgs = {});

    // sh: when the machine has no bun, download the app's pinned one into ~/.imcode/bun
    // (checked against the release's checksums). quiet on stdout
    std::string bunSetup();

    // where an attached file goes on the host: a stamp keeps same-named files apart
    std::string uploadPath(const std::string& name, long long stamp);

    // sh: removes uploads older than a day (shortcut: an agent still reading one older than that loses it)
    std::string cleanUploadsCommand();

} // namespace Remote

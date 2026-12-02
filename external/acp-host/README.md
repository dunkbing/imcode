# acp-host

What an app needs around [acpp](https://github.com/dunkbing/acpp) to run coding agents: which agents exist, how to find or download them, and one agent session as events a UI can poll. Extracted from [DearSQL](https://github.com/dunkbing/dearsql).

| Header | Contents |
|--------|----------|
| `acp_host/agents.hpp` | `AcpAgents`: the catalog, the login shell `PATH`, the argv that launches an agent, opening a terminal for a sign-in |
| `acp_host/registry.hpp` | `AcpRegistry`: the ACP registry, binary downloads with SHA-256, a managed Bun; `AcpRegistryClient` runs them in the background |
| `acp_host/client.hpp` | `AcpClient`: spawn, initialize, session new/load, sign-in restarts; `drainEvents()` once per frame |
| `acp_host/process_runner.hpp` | `ProcessRunner::run`: a command to its exit, with a timeout |
| `acp_host/host.hpp` | `AcpHost::setWake` (wake an idle UI loop), `AsyncOp` |

```cmake
add_subdirectory(external/acpp)
add_subdirectory(external/acp-host)   # after acpp
target_link_libraries(app PRIVATE acp::host)
```

```cpp
AcpRegistry::setInstallRoot(dataDir / "agents");
AcpHost::setWake([] { requestFrame(); });
acp::setLogger(...); // optional

AcpClient client;
client.start(*AcpAgents::resolveInvocation(*AcpAgents::find("claude-code")), cwd, "", "", "");
client.prompt(acp::json::array({acp::textBlock("hello")})); // sent when the session opens
for (auto& ev : client.drainEvents()) { ... }               // each frame
```

Protocol: `IMCODE_ACP_PROTOCOL` picks the ACP version when `AcpClient` starts an agent. Unset or `v1` speaks v1 exactly as before; `auto` offers [v2](https://agentclientprotocol.com/protocol/v2/migration) (Preview) and falls back to v1 for agents that only speak v1 (with a restart when one refuses the second `initialize`); `v2` takes v2 or fails. The events are the same either way: on v2 the turn ends at an `idle` state update, `session/load` becomes `session/resume` with a replay (`SessionReady` after `replay_complete`), a tool call starts at its first update, its diff is built from the patch hunks and a command's terminal output shows under it, and a permission the agent withdraws is answered cancelled. Steering stays v1-only for now.

Dependencies: acpp, cpp-httplib with OpenSSL. Tests: `-DACP_BUILD_EXAMPLES=ON -DACP_HOST_BUILD_TESTS=ON`, then `ctest` (the echo agent on v1, a scripted agent on v2); `acp-host-check` runs a real agent by hand and writes the wire.

MIT.

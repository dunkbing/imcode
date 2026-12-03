// AcpClient on ACP v2 (IMCODE_ACP_PROTOCOL=auto) against a scripted in-process v2 agent whose
// updates are shaped like claude-agent-acp's and codex-acp's: the same AcpEvents as on v1 must come out
#include "acp_host/client.hpp"
#include <acp/agent.hpp>
#include <acp/v2/agent.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// CHECK() is compiled out in RelWithDebInfo: this one always runs
#define CHECK(x)                                                                 \
    do {                                                                         \
        if (!(x)) {                                                              \
            std::printf("FAILED: %s:%d: %s\n", __FILE__, __LINE__, #x);       \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

using acp::json;
namespace v2 = acp::v2;

namespace {
    struct ScriptAgent : v2::Agent {
        acp::AgentConnection* conn = nullptr;
        bool replayAfterAnswer = false; // replay_complete after the resume answer, not before
        json lastPermissionOutcome, withdrawnOutcome;
        std::vector<std::thread> threads;

        ~ScriptAgent() override {
            for (auto& t : threads) {
                t.join();
            }
        }
        void send(const json& update) {
            conn->sessionUpdate("s1", v2::SessionUpdate::fromJson(update));
        }
        v2::InitializeResponse initialize(const v2::InitializeRequest&) override {
            v2::InitializeResponse r;
            r.info = {"script", "", "1", {}};
            r.capabilities.session = true;
            return r;
        }
        v2::NewSessionResponse newSession(const v2::NewSessionRequest&) override {
            return {.sessionId = "s1"};
        }
        v2::ResumeSessionResponse resumeSession(const v2::ResumeSessionRequest& req) override {
            CHECK(req.sessionId == "s1" && !req.replayFrom.is_null());
            const auto replay = [this] {
                send({{"sessionUpdate", "user_message"}, {"messageId", "u0"}, {"content", {{{"type", "text"}, {"text", "earlier question"}}}}});
                send({{"sessionUpdate", "state_update"}, {"state", "idle"}, {"stopReason", "end_turn"}}); // from the history
                send({{"sessionUpdate", "agent_message"}, {"messageId", "m0"}, {"content", {{{"type", "text"}, {"text", "earlier answer"}}}}});
                send({{"sessionUpdate", "replay_complete"}});
            };
            if (replayAfterAnswer) {
                threads.emplace_back([replay] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    replay();
                });
            } else {
                replay();
            }
            return {};
        }
        v2::PromptResponse prompt(const v2::PromptRequest& req) override {
            const std::string text = acp::contentBlockText(req.prompt[0]);
            threads.emplace_back([this, text] {
                std::this_thread::sleep_for(std::chrono::milliseconds(20)); // after the answer
                send({{"sessionUpdate", "state_update"}, {"state", "running"}});
                // the prompt as inserted: the app shows it already
                send({{"sessionUpdate", "user_message"}, {"messageId", "u1"}, {"content", {{{"type", "text"}, {"text", text}}}}});
                if (text == "fail") {
                    send({{"sessionUpdate", "state_update"}, {"state", "idle"}, {"stopReason", "error"}, {"error", {{"code", -32603}, {"message", "model overloaded"}}}});
                    return;
                }
                if (text == "two files") {
                    // a bare unified diff (no diff --git lines) of two files; the first removes a
                    // "-- old comment" line, which reads "--- old comment" inside its hunk
                    send({{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t2"}, {"title", "Edit"}, {"status", "completed"},
                          {"content", {{{"type", "diff"},
                                        {"changes", {{{"operation", "modify"}, {"path", "/w/q.sql"}}, {{"operation", "modify"}, {"path", "/w/b.txt"}}}},
                                        {"patch", {{"format", "git_patch"},
                                                   {"text", "--- q.sql\n+++ q.sql\n@@ -1,3 +1,2 @@\n--- old comment\n select 1;\n\n--- b.txt\n+++ b.txt\n@@ -1 +1 @@\n-p\n+q\n\\ No newline at end of file\n"}}}}}}});
                    send({{"sessionUpdate", "state_update"}, {"state", "idle"}, {"stopReason", "end_turn"}});
                    return;
                }
                send({{"sessionUpdate", "agent_message_chunk"}, {"messageId", "m1"}, {"content", {{"type", "text"}, {"text", "Hel"}}}});
                send({{"sessionUpdate", "agent_message_chunk"}, {"messageId", "m1"}, {"content", {{"type", "text"}, {"text", "lo"}}}});
                send({{"sessionUpdate", "agent_message"}, {"messageId", "m1"}, {"content", {{{"type", "text"}, {"text", "Hello"}}}}});
                // the first update creates the call
                send({{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t1"}, {"title", "Edit a.txt"}, {"kind", "edit"}, {"status", "pending"}});
                send({{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t1"},
                      {"content", {{{"type", "content"}, {"content", {{"type", "text"}, {"text", "ab"}}}},
                                   {{"type", "terminal"}, {"terminalId", "term1"}},
                                   {{"type", "diff"},
                                    {"changes", {{{"operation", "modify"}, {"path", "/w/a.txt"}}}},
                                    {"patch", {{"format", "git_patch"}, {"text", "diff --git /w/a.txt /w/a.txt\n--- /w/a.txt\n+++ /w/a.txt\n@@ -1,2 +1,2 @@\n keep\n-x\n+y\n"}}}}}}});
                send({{"sessionUpdate", "terminal_output_chunk"}, {"terminalId", "term1"}, {"data", "b3V0DQo="}}); // "out\r\n"
                send({{"sessionUpdate", "terminal_update"}, {"terminalId", "term1"}, {"output", {{"data", "Z28K"}}}}); // "go\n"
                // content sent whole again: only the new part is output
                send({{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t1"}, {"status", "completed"},
                      {"content", {{{"type", "content"}, {"content", {{"type", "text"}, {"text", "abcd"}}}}}}});
                // content that does not extend what was sent replaces it
                send({{"sessionUpdate", "tool_call_update"}, {"toolCallId", "t1"},
                      {"content", {{{"type", "content"}, {"content", {{"type", "text"}, {"text", "done"}}}}}}});
                // a permission with a command subject, answered by the app
                v2::RequestPermissionRequest ask;
                ask.sessionId = "s1";
                ask.title = "Run command?";
                ask.description = "Writes outside the workspace";
                ask.subjectType = "command";
                ask.command = "ls";
                ask.cwd = "/w";
                ask.options = {{"allow", "Allow", "allow_once", {}}, {"deny", "Deny", "reject_once", {}}};
                lastPermissionOutcome = conn->requestPermission(ask).get().result;
                // one withdrawn before the app answers
                json id;
                auto withdrawn = conn->requestPermission(ask, nullptr, &id);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                conn->cancelRequest(id);
                withdrawnOutcome = withdrawn.get().result;
                send({{"sessionUpdate", "state_update"}, {"state", "idle"}, {"stopReason", "end_turn"}});
            });
            return {.messageId = "u1"};
        }
    };

    // drain events until one matches, or fail after a few seconds
    std::vector<AcpEvent> until(AcpClient& client, AcpEvent::Type type, std::vector<AcpEvent>& all,
                                const std::function<void(const AcpEvent&)>& each = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            client.tick();
            for (auto& ev : client.drainEvents()) {
                if (each) {
                    each(ev);
                }
                all.push_back(ev);
                if (ev.type == type) {
                    return all;
                }
                if (ev.type == AcpEvent::Type::Exited) {
                    std::printf("FAILED: agent exited\n");
                    std::exit(1);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::printf("FAILED: timed out waiting for event %d\n", static_cast<int>(type));
        std::exit(1);
    }

    // a client on its own pipe to a fresh ScriptAgent
    struct Rig {
        ScriptAgent agent;
        std::unique_ptr<acp::AgentConnection> agentConn;
        AcpClient client;
        explicit Rig(const std::string& resume = "", bool replayAfterAnswer = false) {
            agent.replayAfterAnswer = replayAfterAnswer;
            auto [agentSide, clientSide] = acp::pipePair();
            agentConn = std::make_unique<acp::AgentConnection>(static_cast<v2::Agent&>(agent), std::move(agentSide));
            agent.conn = agentConn.get();
            auto transport = std::make_shared<std::unique_ptr<acp::Transport>>(std::move(clientSide));
            const auto [ok, err] = client.startOver(
                [transport](auto, std::string&) { return std::move(*transport); }, "/w", resume);
            CHECK(ok && err.empty());
        }
        ~Rig() {
            client.stop();
            agentConn->close();
        }
    };

    void turn() {
        Rig rig;
        std::vector<AcpEvent> all;
        until(rig.client, AcpEvent::Type::SessionReady, all);
        rig.client.prompt(json::array({acp::textBlock("hi")}));
        // the first permission is answered; the second is left for the agent to withdraw, and a
        // click after that goes nowhere
        json withdrawnId;
        int asked = 0;
        until(rig.client, AcpEvent::Type::TurnEnded, all, [&](const AcpEvent& ev) {
            if (ev.type == AcpEvent::Type::Permission) {
                if (asked++ == 0) {
                    rig.client.respondPermission(ev.permission.rpcId, "allow");
                } else {
                    withdrawnId = ev.permission.rpcId;
                }
            }
            if (ev.type == AcpEvent::Type::Info && ev.text == "The agent withdrew its request.") {
                rig.client.respondPermission(withdrawnId, "allow"); // no-op: answered cancelled already
            }
        });
        std::string reply, toolOut, replaced;
        int toolCalls = 0, permissions = 0, userEchoes = 0, withdrawnInfo = 0;
        std::vector<AcpToolCall::Diff> diffs;
        for (const auto& ev : all) {
            switch (ev.type) {
            case AcpEvent::Type::MessageDelta:
                reply += ev.text;
                break;
            case AcpEvent::Type::UserMessageDelta:
                ++userEchoes;
                break;
            case AcpEvent::Type::ToolCall:
                ++toolCalls;
                CHECK(ev.tool.id == "t1" && ev.tool.title == "Edit a.txt" && ev.tool.status == "pending");
                break;
            case AcpEvent::Type::ToolCallUpdate:
                CHECK(ev.tool.id == "t1");
                (ev.tool.replaceOutput ? replaced : toolOut) += ev.tool.output;
                if (!ev.tool.diffs.empty()) {
                    diffs = ev.tool.diffs;
                }
                break;
            case AcpEvent::Type::Permission:
                ++permissions;
                CHECK(ev.permission.title == "Run command?\nWrites outside the workspace\n$ ls");
                break;
            case AcpEvent::Type::Info:
                withdrawnInfo += ev.text == "The agent withdrew its request.";
                break;
            case AcpEvent::Type::TurnEnded:
                CHECK(ev.text == "end_turn");
                break;
            default:
                break;
            }
        }
        CHECK(reply == "Hello");     // two chunks, then the same message whole: once
        CHECK(userEchoes == 0);      // the inserted prompt is not shown twice
        CHECK(toolCalls == 1);       // created by its first update
        CHECK(toolOut == "about\ngo\ncd"); // content, terminal output (both kinds), then only the new part of the resend
        CHECK(replaced == "done");
        CHECK(diffs.size() == 1 && diffs[0].path == "/w/a.txt" && diffs[0].oldText == "keep\nx\n" && diffs[0].newText == "keep\ny\n");
        CHECK(permissions == 2 && withdrawnInfo == 1);
        CHECK(rig.agent.lastPermissionOutcome["outcome"]["optionId"] == "allow");
        CHECK(rig.agent.withdrawnOutcome["outcome"]["outcome"] == "cancelled");
        CHECK(!rig.client.isTurnActive());
        std::puts("v2 turn: ok");
    }

    // a v1-only agent that answers one initialize per connection: auto offers v2, gets v1, and the
    // v1 re-initialize is refused, so the client starts over on a new connection, on v1
    struct StrictV1Agent : acp::Agent {
        int inits = 0;
        std::vector<int> versions; // protocolVersion of each initialize that got an answer
        acp::InitializeResponse initialize(const acp::InitializeRequest& req) override {
            if (inits++ > 0) {
                throw acp::RpcError{acp::ErrorCode::InvalidRequest, "already initialized", json()};
            }
            versions.push_back(req.protocolVersion);
            acp::InitializeResponse r;
            r.protocolVersion = 1;
            return r;
        }
        acp::NewSessionResponse newSession(const acp::NewSessionRequest&) override {
            return {.sessionId = "v1-session"};
        }
        acp::PromptResponse prompt(const acp::PromptRequest&) override {
            return {.stopReason = "end_turn"};
        }
    };

    void reconnectOnV1() {
        std::vector<std::unique_ptr<StrictV1Agent>> agents;
        std::vector<std::unique_ptr<acp::AgentConnection>> conns;
        int opens = 0;
        AcpClient client;
        const auto [ok, err] = client.startOver(
            [&](auto, std::string&) -> std::unique_ptr<acp::Transport> {
                ++opens;
                auto [agentSide, clientSide] = acp::pipePair();
                agents.push_back(std::make_unique<StrictV1Agent>());
                conns.push_back(std::make_unique<acp::AgentConnection>(static_cast<acp::Agent&>(*agents.back()), std::move(agentSide)));
                return std::move(clientSide);
            },
            "/w");
        CHECK(ok && err.empty());
        std::vector<AcpEvent> all;
        until(client, AcpEvent::Type::SessionReady, all);
        bool restarted = false;
        for (const auto& ev : all) {
            restarted = restarted || (ev.type == AcpEvent::Type::Info && ev.text == "Restarting the agent on ACP v1...");
            CHECK(ev.type != AcpEvent::Type::Error);
        }
        CHECK(restarted && opens == 2 && client.sessionId() == "v1-session");
        CHECK(agents[0]->versions == std::vector<int>{2}); // the v2 offer, answered with 1
        CHECK(agents[1]->versions == std::vector<int>{1}); // the restart sends v1 only
        client.stop();
        for (auto& c : conns) {
            c->close();
        }
        std::puts("a v1 agent refuses the re-initialize: restarted on v1: ok");
    }

    void twoFileDiff() {
        Rig rig;
        std::vector<AcpEvent> all;
        until(rig.client, AcpEvent::Type::SessionReady, all);
        rig.client.prompt(json::array({acp::textBlock("two files")}));
        until(rig.client, AcpEvent::Type::TurnEnded, all);
        std::vector<AcpToolCall::Diff> diffs;
        for (const auto& ev : all) {
            if (ev.type == AcpEvent::Type::ToolCall) {
                diffs = ev.tool.diffs;
            }
        }
        CHECK(diffs.size() == 2);
        CHECK(diffs[0].path == "/w/q.sql" && diffs[0].oldText == "-- old comment\nselect 1;\n\n" && diffs[0].newText == "select 1;\n\n");
        CHECK(diffs[1].path == "/w/b.txt" && diffs[1].oldText == "p\n" && diffs[1].newText == "q\n");
        std::puts("v2 diff from a two-file patch: ok");
    }

    void failedTurn() {
        Rig rig;
        std::vector<AcpEvent> all;
        until(rig.client, AcpEvent::Type::SessionReady, all);
        rig.client.prompt(json::array({acp::textBlock("fail")}));
        until(rig.client, AcpEvent::Type::Error, all);
        CHECK(all.back().text.find("model overloaded") != std::string::npos);
        for (const auto& ev : all) {
            CHECK(ev.type != AcpEvent::Type::TurnEnded);
        }
        CHECK(!rig.client.isTurnActive());
        std::puts("v2 idle error: ok");
    }

    // the replay arrives before or after the resume's answer; SessionReady comes after it either way
    void resume(bool replayAfterAnswer) {
        Rig rig("s1", replayAfterAnswer);
        std::vector<AcpEvent> all;
        until(rig.client, AcpEvent::Type::SessionReady, all);
        std::string user, reply;
        for (const auto& ev : all) {
            user += ev.type == AcpEvent::Type::UserMessageDelta ? ev.text : "";
            reply += ev.type == AcpEvent::Type::MessageDelta ? ev.text : "";
            CHECK(ev.type != AcpEvent::Type::TurnEnded); // the history's idle is not a turn ending now
        }
        CHECK(user == "earlier question" && reply == "earlier answer");
        CHECK(rig.client.sessionId() == "s1");
        std::printf("v2 resume, replay %s the answer: ok\n", replayAfterAnswer ? "after" : "before");
    }
} // namespace

int main() {
#ifdef _WIN32
    _putenv_s("IMCODE_ACP_PROTOCOL", "auto");
#else
    setenv("IMCODE_ACP_PROTOCOL", "auto", 1);
#endif
    turn();
    twoFileDiff();
    reconnectOnV1();
    failedTurn();
    resume(false);
    resume(true);
    std::puts("ok");
    return 0;
}

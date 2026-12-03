// a real agent through AcpClient, by hand (not a ctest): prints the events and writes the wire
//   acp-host-check [--prompt TEXT] [--resume ID] [--history] [--cancel-after MS] [--reject]
//                  [--auth METHOD] [--set ID=VALUE] [--wire FILE] [--timeout S] -- agent argv...
// runs in the current folder; IMCODE_ACP_PROTOCOL picks the version as in the app
#include "acp_host/client.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
    const char* name(AcpEvent::Type t) {
        static const char* names[] = {"SessionReady", "ResumeFailed", "Info", "UserMessageDelta", "MessageDelta",
                                      "ThoughtDelta", "ToolCall", "ToolCallUpdate", "Plan", "Commands",
                                      "ConfigOptions", "Sessions", "Usage", "Title", "Permission",
                                      "AuthRequired", "TurnEnded", "SteerResult", "Error", "Exited"};
        return names[static_cast<int>(t)];
    }
    std::string oneLine(std::string s, size_t max = 160) {
        for (char& c : s) {
            if (c == '\n') {
                c = '|';
            }
        }
        return s.size() > max ? s.substr(0, max) + "..." : s;
    }
} // namespace

int main(int argc, char** argv) {
    std::string prompt, resume, wireFile, set, auth;
    int cancelAfterMs = -1, timeoutS = 120;
    bool reject = false, history = false;
    std::vector<std::string> agent;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--") {
            agent.assign(argv + i + 1, argv + argc);
            break;
        }
        const auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--prompt") {
            prompt = next();
        } else if (a == "--resume") {
            resume = next();
        } else if (a == "--history") {
            history = true;
        } else if (a == "--cancel-after") {
            cancelAfterMs = std::atoi(next().c_str());
        } else if (a == "--auth") {
            auth = next(); // on AuthRequired, sign in with this method once
        } else if (a == "--set") {
            set = next(); // a config option, set before the prompt (mode=default asks permissions)
        } else if (a == "--reject") {
            reject = true;
        } else if (a == "--wire") {
            wireFile = next();
        } else if (a == "--timeout") {
            timeoutS = std::atoi(next().c_str());
        }
    }
    if (agent.empty()) {
        std::fprintf(stderr, "usage: acp-host-check [options] -- agent argv...\n");
        return 2;
    }

    AcpClient client;
    client.setHistoryShown(history);
    if (const auto [ok, err] = client.start(agent, std::filesystem::current_path().string(), "", "", "", resume); !ok) {
        std::printf("start failed: %s\n", err.c_str());
        return 1;
    }
    if (!prompt.empty() && set.empty()) {
        client.prompt(acp::json::array({acp::textBlock(prompt)}));
    }
    int rc = 3; // timed out
    const auto t0 = std::chrono::steady_clock::now();
    const auto ms = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    };
    long long firstOutput = -1;
    bool cancelled = false, done = false, setting = false;
    while (!done && ms() < timeoutS * 1000LL) {
        client.tick();
        for (const auto& ev : client.drainEvents()) {
            std::string detail = ev.text;
            if (ev.type == AcpEvent::Type::ToolCall || ev.type == AcpEvent::Type::ToolCallUpdate) {
                detail = ev.tool.id + " [" + ev.tool.status + "] " + ev.tool.title + (ev.tool.replaceOutput ? " out:=" : " out=") + oneLine(ev.tool.output, 60);
                for (const auto& d : ev.tool.diffs) {
                    detail += " diff:" + d.path + " -" + std::to_string(d.oldText.size()) + "/+" + std::to_string(d.newText.size());
                }
            } else if (ev.type == AcpEvent::Type::Permission) {
                detail = ev.permission.title;
            } else if (ev.type == AcpEvent::Type::ConfigOptions) {
                detail.clear();
                for (const auto& o : ev.configOptions) {
                    detail += o.id + "=" + (o.currentValue.is_string() ? o.currentValue.get<std::string>() : o.currentValue.dump()) + " ";
                }
            } else if (ev.type == AcpEvent::Type::AuthRequired) {
                detail.clear();
                for (const auto& m : ev.authMethods) {
                    detail += m.id + "(" + m.type + ") ";
                }
            } else if (ev.type == AcpEvent::Type::Usage) {
                detail = std::to_string(ev.used) + "/" + std::to_string(ev.size);
            } else if (ev.type == AcpEvent::Type::Plan) {
                detail = std::to_string(ev.plan.size()) + " entries";
            } else if (ev.type == AcpEvent::Type::Commands) {
                detail = std::to_string(ev.commands.size()) + " commands";
            }
            std::printf("%6lld %s %s\n", ms(), name(ev.type), oneLine(detail).c_str());
            std::fflush(stdout);
            switch (ev.type) {
            case AcpEvent::Type::MessageDelta:
            case AcpEvent::Type::ToolCall:
                if (firstOutput < 0) {
                    firstOutput = ms();
                }
                break;
            case AcpEvent::Type::Permission: {
                std::string pick;
                for (const auto& o : ev.permission.options) {
                    if (pick.empty() && o.kind.starts_with(reject ? "reject" : "allow")) {
                        pick = o.optionId;
                    }
                }
                client.respondPermission(ev.permission.rpcId, pick);
                break;
            }
            case AcpEvent::Type::SessionReady:
                std::printf("       session %s (protocol %s)\n", client.sessionId().c_str(),
                            std::getenv("IMCODE_ACP_PROTOCOL") ? std::getenv("IMCODE_ACP_PROTOCOL") : "unset");
                if (const auto eq = set.find('='); eq != std::string::npos) {
                    setting = true;
                    client.setConfigOption(set.substr(0, eq), set.substr(eq + 1));
                    break;
                }
                if (prompt.empty()) {
                    rc = 0;
                    done = true; // a resume check: the replay came before this
                }
                break;
            case AcpEvent::Type::ConfigOptions:
                if (std::exchange(setting, false) && !prompt.empty()) {
                    client.prompt(acp::json::array({acp::textBlock(prompt)}));
                }
                break;
            case AcpEvent::Type::TurnEnded:
                rc = 0;
                done = true;
                break;
            case AcpEvent::Type::AuthRequired:
                if (!auth.empty()) {
                    client.authenticate(std::exchange(auth, {}));
                    break;
                }
                rc = 4;
                done = true;
                break;
            case AcpEvent::Type::Error:
                if (client.isSessionReady()) {
                    break; // a failed turn: the agent may go on
                }
                [[fallthrough]];
            case AcpEvent::Type::ResumeFailed:
            case AcpEvent::Type::Exited:
                rc = 1;
                done = true;
                break;
            default:
                break;
            }
        }
        if (cancelAfterMs >= 0 && !cancelled && firstOutput >= 0 && ms() - firstOutput >= cancelAfterMs) {
            cancelled = true;
            std::printf("%6lld (cancel)\n", ms());
            client.cancelTurn();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // trailing updates into the wire
    if (!wireFile.empty()) {
        size_t count = 0;
        std::ofstream out(wireFile);
        for (const auto& line : client.wire(count)) {
            out << line.dir << ' ' << line.text << '\n';
        }
    }
    client.stop();
    std::printf("exit %d\n", rc);
    return rc;
}

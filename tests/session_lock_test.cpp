#include "../src/session_lock.hpp"
#include <memory>

#ifdef _WIN32
static unsigned long pidNow() { return GetCurrentProcessId(); }
static const char* homeVar() { return "USERPROFILE"; }
#else
static unsigned long pidNow() { return static_cast<unsigned long>(getpid()); }
static const char* homeVar() { return "HOME"; }
#endif

int main() {
    int failed = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAILED: %s\n", what);
            ++failed;
        }
    };
    std::string owner;
    const std::string id = "lock-test-" + std::to_string(pidNow());
    auto first = SessionLock::take(id, owner);
    check(first != nullptr, "the first takes it");
    auto second = SessionLock::take(id, owner);
    check(second == nullptr, "a second is refused while the first lives");
    check(owner == std::to_string(pidNow()), "the owner is named");
    first.reset();
    check(SessionLock::take(id, owner) != nullptr, "free again once released");
    check(SessionLock::take("", owner) != nullptr, "no session id: nothing to lock");
    std::remove((std::string(std::getenv(homeVar())) + "/.imcode/session-locks/" + id + ".lock").c_str());
    std::puts(failed ? "session-lock: failed" : "session-lock: ok");
    return failed ? 1 : 0;
}

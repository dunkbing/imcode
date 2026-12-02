// the core's pure parts: item wire form, the per-thread event log, the client's mirror
#include "../src/core_log.hpp"
#include "../src/core_wire.hpp"
#include <cstdio>

using CoreLog::Event;

static int failed = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);      \
            ++failed;                                                  \
        }                                                              \
    } while (0)

int main() {
    // an item survives the wire
    Item tool{.kind = Item::Kind::Tool, .text = "x", .toolId = "c1", .toolTitle = "Edit", .toolStatus = "completed"};
    tool.changes.push_back({.path = "a.txt", .lines = {{'+', "new"}, {'-', "old"}}, .added = 1, .removed = 1});
    tool.permission.options.push_back({.optionId = "o", .name = "Allow", .kind = "allow_once"});
    Item perm{.kind = Item::Kind::Permission, .answered = true, .choice = "Allow"};
    perm.permission.title = "Run ls?";
    perm.permission.rpcId = 7;
    perm.permission.options.push_back({.optionId = "o", .name = "Allow", .kind = "allow_once"});
    const Item back = CoreWire::itemFromJson(CoreWire::toJson(tool));
    CHECK(back.kind == Item::Kind::Tool && back.toolId == "c1" && back.changes.size() == 1 &&
          back.changes[0].lines.size() == 2 && back.changes[0].lines[1].kind == '-' && back.changes[0].added == 1);
    const Item permBack = CoreWire::itemFromJson(CoreWire::toJson(perm));
    CHECK(permBack.answered && permBack.choice == "Allow" && permBack.permission.title == "Run ls?" &&
          permBack.permission.options.size() == 1 && permBack.permission.options[0].optionId == "o" && permBack.permission.rpcId == 7);
    CHECK(CoreWire::toJson(Item{.kind = Item::Kind::User, .text = "hi"}).size() == 2); // unset fields stay off the wire

    // diffing a transcript: a streamed reply is one changed item, a replaced history starts early
    using J = nlohmann::json;
    std::vector<J> a{J{{"t", "1"}}, J{{"t", "2"}}};
    std::vector<J> b{J{{"t", "1"}}, J{{"t", "2 more"}}, J{{"t", "3"}}};
    const auto change = CoreLog::diffItems(a, b);
    CHECK(change && change->from == 1 && change->items.size() == 2);
    CHECK(!CoreLog::diffItems(a, a));
    const auto shrunk = CoreLog::diffItems(b, a);
    CHECK(shrunk && shrunk->from == 1 && shrunk->items.size() == 1);
    const auto cut = CoreLog::diffItems(b, {b[0]});
    CHECK(cut && cut->from == 1 && cut->items.empty());

    // log and mirror: events apply in order; a resume sends only what was missed
    CoreLog::Log log("core1", 3);
    CoreLog::Mirror mirror;
    const auto feed = [&](const Event& e) { return mirror.apply(e); };
    CHECK(feed(log.add("t1", "created", {{"record", {{"title", "x"}}}})));
    CHECK(feed(log.add("t1", "items", {{"from", 0}, {"items", J::array({J{{"t", "1"}}})}})));
    CHECK(feed(log.add("t1", "items", {{"from", 0}, {"items", J::array({J{{"t", "12"}}, J{{"t", "b"}}})}})));
    CHECK(mirror.threads["t1"].items.size() == 2 && mirror.threads["t1"].items[0]["t"] == "12" &&
          mirror.threads["t1"].seq == 3);
    feed(log.add("t1", "record", {{"title", "y"}, {"busy", true}}));
    CHECK(mirror.threads["t1"].record["title"] == "y" && mirror.threads["t1"].record["busy"] == true);
    // a gap is refused, not applied
    Event gap{9, "t1", "record", {{"title", "z"}}};
    CHECK(!mirror.apply(gap) && mirror.threads["t1"].record["title"] == "y");

    // the ring holds three (seq 2..4): a client at 1 can still resume, one at 0 needs a snapshot of this thread
    const auto some = log.after("t1", 3);
    CHECK(some && some->size() == 1 && (*some)[0].seq == 4);
    CHECK(log.after("t1", 4) && log.after("t1", 4)->empty());
    CHECK(!log.after("t1", 0) && log.after("t1", 1) && log.after("t1", 1)->size() == 3);
    CHECK(!log.after("t1", 99));                       // from another instance
    CHECK(log.after("none", 0) && !log.after("none", 5));

    // a removed thread leaves the mirror
    mirror.apply(log.add("t1", "removed", {}));
    CHECK(!mirror.threads.contains("t1"));

    std::printf(failed ? "core test: %d failed\n" : "core test: ok\n", failed);
    return failed ? 1 : 0;
}

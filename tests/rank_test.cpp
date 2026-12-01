#include "../src/rank.hpp"
#include <cstdio>

int main() {
    int failed = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAILED: %s\n", what);
            ++failed;
        }
    };
    using Rank::score;
    check(score("src/thread.cpp", "thread") > score("src/thread_view.cpp", "thread"), "the shorter name first");
    check(score("src/thread_view.cpp", "thread") > score("docs/thread/notes.md", "thread"), "the file name before a folder");
    check(score("README.md", "readme") > 0, "case does not matter");
    check(score("src/thread_view.cpp", "tvw") > 0, "letters in order");
    check(score("src/thread.cpp", "thraed") > 0, "a swapped letter still matches");
    check(score("src/thread.cpp", "xyz") < 0, "no match");
    check(score("a/b.txt", "") == 0, "empty matches everything");
    std::puts(failed ? "rank: failed" : "rank: ok");
    return failed ? 1 : 0;
}

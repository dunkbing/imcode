#include "../src/link.hpp"
#include <cstdio>

int main() {
    struct { const char* url; const char* scheme; } cases[] = {
        {"https://a.dev/x", "https"}, {"HTTP://A.DEV", "http"}, {"mailto:a@b.dev", "mailto"}, {"file:///etc/passwd", "file"},
        {"javascript:alert(1)", "javascript"}, {"vscode://file/a", "vscode"}, {"src/main.cpp", ""}, {"main.cpp:42", ""},
        {"C:\\dir\\a.txt", ""}, {"#anchor", ""}, {"./a:b", ""}, {"", ""}, {"a", ""}, {"docs/readme.md", ""},
    };
    int bad = 0;
    for (const auto& c : cases) {
        if (linkScheme(c.url) != c.scheme) {
            std::printf("FAIL %s -> '%s' (want '%s')\n", c.url, linkScheme(c.url).c_str(), c.scheme);
            ++bad;
        }
    }
    return bad ? 1 : 0;
}

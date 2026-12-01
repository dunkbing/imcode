#include "../src/paste.hpp"
#include <cstdio>
#include <fstream>

namespace fs = std::filesystem;
using Item = imshell::Clipboard::Item;

static int bad = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++bad;
    }
}
static Item file(const fs::path& p) {
    return {{{"text/uri-list", "file://" + p.string() + "\r\n"}, {"text/plain", p.filename().string()}}};
}

int main() {
    const fs::path dir = fs::temp_directory_path() / "imcode-paste-test";
    fs::remove_all(dir);
    fs::create_directories(dir / "folder");
    std::ofstream(dir / "a b.txt") << "a";
    std::ofstream(dir / "c.png") << "c";
    const std::string space = "file://" + (dir / "a%20b.txt").string() + "\n"; // a url with an escaped space

    // several copied files: all attached, in order, the text beside them ignored
    auto r = attachmentsFromClipboard({file(dir / "c.png"), {{{"text/uri-list", space}}}}, dir / "tmp");
    check(r.files.size() == 2 && r.files[0] == (dir / "c.png").string() && r.files[1] == (dir / "a b.txt").string(), "two files");
    check(r.notes.empty(), "no notes for files");
    // a folder and a missing file: left out with a note each, the file still attached
    r = attachmentsFromClipboard({file(dir / "folder"), file(dir / "gone.txt"), file(dir / "c.png")}, dir / "tmp");
    check(r.files.size() == 1 && r.notes.size() == 2, "folder and missing file");
    // a picture (a screenshot): saved as a png; its path-less item wins over a file reference beside it
    Item shot{{{"image/png", "PNGDATA"}}};
    r = attachmentsFromClipboard({shot}, dir / "tmp");
    check(r.files.size() == 1 && r.files[0].ends_with(".png") && r.image, "picture saved");
    r = attachmentsFromClipboard({shot, file(dir / "c.png")}, dir / "tmp");
    check(r.files.size() == 1 && r.files[0].starts_with((dir / "tmp").string()), "picture wins over its temp file");
    // text only: nothing attached, no note
    r = attachmentsFromClipboard({{{{"text/plain", "hello"}}}}, dir / "tmp");
    check(r.files.empty() && r.notes.empty(), "text only");
    // nothing on the clipboard
    r = attachmentsFromClipboard({}, dir / "tmp");
    check(r.files.empty() && r.notes.empty() && r.kinds.empty(), "empty");
    fs::remove_all(dir);
    return bad ? 1 : 0;
}

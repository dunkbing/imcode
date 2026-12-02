#include "tip.hpp"
#include "app.hpp"
#include "git_local.hpp"
#include "home.hpp"
#include "trace.hpp"
#include "imshell/resizable.hpp"

#include "imshell/image.hpp"
#include "imshell/native_menu.hpp"

#include "acp_host/agents.hpp"
#include "acp_host/process_runner.hpp"
#include "imshell/button.hpp"
#include "imshell/components.hpp"
#include "imshell/frames.hpp"
#include "colors.hpp"
#include "code_colors.hpp"
#include <algorithm>
#include <chrono>
#include <deque>
#include <format>
#include <cstring>
#include <fstream>
#include <optional>

using Theme = imshell::Theme;
namespace ui = imshell::ui;
namespace fs = std::filesystem;
using Files = App::Files;

namespace {
    constexpr bool kFileSearch = false; // the "Search files" box above the tree: off for now, the filter code stays
    constexpr size_t textBytes = 1 << 20;
    constexpr int maxLineBytes = 2000;
    constexpr size_t maxIndexed = 20000;

    std::string under(const std::string& cwd, const std::string& path) {
        return path.empty() ? cwd : cwd + "/" + path;
    }

    // a file on a host saved in ~/Downloads under a free name; what to tell the user
    // shortcut: read whole into memory (capped), no progress; stream it in chunks for big files
    std::string download(const std::string& host, const std::string& full, const std::string& name) {
        trace::Span timed("files.download", std::format("host={} name={}", host, name));
        constexpr size_t cap = 512u << 20;
        const char* home = homeEnv();
        if (!home) {
            return "Could not find the Downloads folder.";
        }
        Ssh::Error failed;
        const auto session = Ssh::session(host, "", failed);
        if (!session) {
            return failed.message;
        }
        std::string error;
        const std::string bytes = session->read(full, cap, error);
        if (!error.empty()) {
            return error;
        }
        if (bytes.size() >= cap) {
            return name + " is over 512 MB: not downloaded.";
        }
        const fs::path dir = fs::path(home) / "Downloads";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path base(name);
        fs::path target = dir / base;
        for (int n = 1; fs::exists(target, ec); ++n) {
            target = dir / (base.stem().string() + std::format(" ({})", n) + base.extension().string());
        }
        if (!(std::ofstream(target, std::ios::binary) << bytes)) {
            return "Could not write " + target.string();
        }
        return "Saved to ~/Downloads/" + target.filename().string();
    }

    // files from this machine copied into a folder of the project, here or on its host, each under a
    // free name; what to tell the user. shortcut: read whole into memory (capped), no progress
    std::string copyIn(const std::string& host, const std::string& dir, const std::string& rel, const std::vector<std::string>& paths) {
        trace::Span timed("files.upload", std::format("host={} files={}", host.empty() ? "local" : host, paths.size()));
        constexpr size_t cap = 512u << 20;
        std::shared_ptr<Ssh::Session> session;
        std::set<std::string> taken;
        std::error_code ec;
        if (!host.empty()) {
            Ssh::Error failed;
            session = Ssh::session(host, "", failed);
            if (!session) {
                return failed.message;
            }
            std::string error;
            for (const auto& entry : session->list(dir, error)) {
                taken.insert(entry.name);
            }
        }
        std::string last, notes;
        int done = 0;
        for (const auto& source : paths) {
            const fs::path from(source);
            if (fs::is_directory(from, ec)) {
                notes += " " + from.filename().string() + " is a folder: not uploaded.";
                continue;
            }
            std::string name = from.filename().string();
            for (int n = 1; host.empty() ? fs::exists(fs::path(dir) / name, ec) : taken.contains(name); ++n) {
                name = from.stem().string() + std::format(" ({})", n) + from.extension().string();
            }
            std::string error;
            if (host.empty()) {
                fs::copy_file(from, fs::path(dir) / name, ec);
                if (ec) {
                    error = ec.message();
                }
            } else {
                std::ifstream in(from, std::ios::binary);
                std::string bytes(std::istreambuf_iterator<char>(in), {});
                if (!in && !in.eof()) {
                    error = "Could not read " + source;
                } else if (bytes.size() >= cap) {
                    error = name + " is over 512 MB: not uploaded.";
                } else if (!session->write(dir + "/" + name, bytes, error) && error.empty()) {
                    error = "Could not write " + name;
                }
            }
            if (!error.empty()) {
                return error;
            }
            taken.insert(name);
            last = rel.empty() ? name : rel + "/" + name;
            ++done;
        }
        if (done == 0) {
            return notes.empty() ? "Nothing to upload." : notes.substr(1);
        }
        return (done == 1 ? "Uploaded to " + last : std::format("Uploaded {} files to {}", done, rel.empty() ? "the project root" : rel)) + notes;
    }

    // what is in a folder, here or over sftp: folders first, then by name
    std::vector<Ssh::Entry> list(const std::string& host, const std::string& path, std::string& error) {
        if (!host.empty()) {
            Ssh::Error failed;
            const auto session = Ssh::session(host, "", failed);
            error = failed.message;
            return session ? session->list(path, error) : std::vector<Ssh::Entry>{};
        }
        std::vector<Ssh::Entry> out;
        std::error_code ec;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code ignored;
            out.push_back({it->path().filename().string(), it->is_directory(ignored)});
        }
        if (ec) {
            error = ec.message();
        }
        std::ranges::sort(out, [](const Ssh::Entry& a, const Ssh::Entry& b) {
            return a.dir != b.dir ? a.dir : a.name < b.name;
        });
        return out;
    }

    // pictures: told by their first bytes, else by extension. the decoder (imshell) takes PNG, JPEG, GIF (first frame),
    // BMP and TGA; an ICO is unpacked to the PNG or BMP inside it; the rest get a plain message
    struct PictureKind {
        const char* name = "";
        bool decodes = false;
    };
    PictureKind pictureKind(const std::string& ext, const std::string& b) {
        const auto has = [&](size_t at, const char* s) { return b.compare(at, std::strlen(s), s) == 0; };
        if (has(0, "\x89PNG")) return {"PNG", true};
        if (has(0, "\xFF\xD8\xFF")) return {"JPEG", true};
        if (has(0, "GIF8")) return {"GIF", true};
        if (has(0, "BM") && ext == ".bmp") return {"BMP", true};
        if (b.size() >= 6 && b.compare(0, 4, std::string("\0\0\1\0", 4)) == 0 && ext == ".ico") return {"ICO", true};
        if (has(0, "RIFF") && b.size() > 12 && has(8, "WEBP")) return {"WebP", false};
        if (has(0, "II*") || has(0, "MM")) {
            if (ext == ".tif" || ext == ".tiff") return {"TIFF", false};
        }
        if (b.size() > 12 && has(4, "ftyp")) {
            if (has(8, "avif") || has(8, "avis")) return {"AVIF", false};
            if (has(8, "heic") || has(8, "heix") || has(8, "mif1")) return {"HEIC", false};
        }
        if (ext == ".tga") return {"TGA", true}; // no signature
        return {};
    }
    bool pictureExtension(const std::string& ext) {
        for (const char* e : {".png", ".jpg", ".jpeg", ".jpe", ".gif", ".bmp", ".tga", ".ico", ".webp", ".tif", ".tiff", ".heic", ".heif", ".avif"}) {
            if (ext == e) return true;
        }
        return false;
    }
    // the largest picture of an ICO as a PNG or BMP file the decoder takes (a BMP inside an ICO has no file header, a
    // doubled height for its mask, and the mask after the colours); empty when it holds nothing usable
    std::string unpackIco(const std::string& ico) {
        const auto u16 = [&](size_t at) { return at + 2 <= ico.size() ? static_cast<unsigned>(static_cast<unsigned char>(ico[at]) | static_cast<unsigned char>(ico[at + 1]) << 8) : 0u; };
        const auto u32 = [&](size_t at) { return u16(at) | u16(at + 2) << 16; };
        size_t bestAt = 0, bestSize = 0;
        for (unsigned i = 0, n = std::min(u16(4), 64u); i < n; ++i) {
            const size_t entry = 6 + 16 * i, size = u32(entry + 8), offset = u32(entry + 12);
            if (size > bestSize && offset + size <= ico.size()) {
                bestSize = size, bestAt = offset;
            }
        }
        if (bestSize < 16) {
            return {};
        }
        std::string image = ico.substr(bestAt, bestSize);
        if (image.starts_with("\x89PNG")) {
            return image;
        }
        if (image.size() < 40 || u32(bestAt) != 40) {
            return {};
        }
        const unsigned width = u32(bestAt + 4), height = u32(bestAt + 8) / 2, bits = u16(bestAt + 14), used = u32(bestAt + 32);
        const unsigned palette = bits <= 8 ? (used ? used : 1u << bits) * 4 : 0;
        std::string bmp = "BM";
        const auto put32 = [&](std::string& s, unsigned v) { for (int k = 0; k < 4; ++k) s.push_back(static_cast<char>(v >> (8 * k) & 0xFF)); };
        put32(bmp, static_cast<unsigned>(14 + image.size()));
        put32(bmp, 0);
        put32(bmp, 14 + 40 + palette);
        for (int k = 0; k < 4; ++k) image[8 + k] = static_cast<char>(height >> (8 * k) & 0xFF);
        (void)width;
        return bmp + image;
    }

    Files::Doc read(const std::string& host, const std::string& cwd, const std::string& path, int epoch) {
        Files::Doc doc;
        doc.epoch = epoch;
        doc.path = path;
        const std::string full = under(cwd, path);
        const std::string ext = [&] {
            std::string e = fs::path(path).extension().string();
            std::ranges::transform(e, e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return e;
        }();
        const bool picture = pictureExtension(ext); // confirmed by the first bytes below
        const size_t maxBytes = picture ? 16u << 20 : textBytes;
        // one byte over the limit tells a larger file from one that just fits
        if (!host.empty()) {
            Ssh::Error failed;
            const auto session = Ssh::session(host, "", failed);
            doc.note = failed.message;
            if (session) {
                doc.text = session->read(full, maxBytes + 1, doc.note);
            }
        } else if (std::ifstream in(full, std::ios::binary); in) {
            doc.text.resize(maxBytes + 1);
            in.read(doc.text.data(), static_cast<std::streamsize>(doc.text.size()));
            doc.text.resize(static_cast<size_t>(in.gcount()));
        } else {
            doc.note = "Could not open " + full;
        }
        if (!doc.note.empty()) {
            doc.text.clear();
        } else if (picture && doc.text.size() > maxBytes) {
            doc.text.clear();
            doc.note = "A picture larger than 16 MB: not shown.";
        } else if (const PictureKind kind = pictureKind(ext, doc.text); picture || kind.name[0]) {
            if (!kind.name[0]) {
                doc.text.clear();
                doc.note = "Not a picture, or a damaged one: not shown.";
            } else if (!kind.decodes) {
                doc.text.clear();
                doc.note = std::string(kind.name) + " pictures cannot be shown yet.";
            } else if (std::string bytes = std::string(kind.name) == "ICO" ? unpackIco(doc.text) : std::move(doc.text); bytes.empty()) {
                doc.text.clear();
                doc.note = "This icon could not be read.";
            } else {
                doc.image = std::move(bytes);
                doc.text.clear();
            }
        } else if (doc.text.substr(0, 8192).find('\0') != std::string::npos) {
            doc.text.clear();
            doc.note = "A binary file: not shown.";
        } else if (doc.text.size() > maxBytes) {
            const size_t cut = doc.text.rfind('\n', maxBytes);
            doc.text.resize(cut == std::string::npos ? maxBytes : cut);
            doc.note = "Larger than 1 MB: only the first part is shown.";
        }
        const Syntax::Lang lang = Syntax::langOf(fs::path(path).filename().string());
        std::vector<Syntax::Span> spans;
        bool carry = false;
        int widest = 0;
        for (size_t at = 0; at < doc.text.size();) {
            const size_t end = std::min(doc.text.find('\n', at), doc.text.size());
            doc.lines.push_back(static_cast<int>(at));
            doc.carry.push_back(carry);
            Syntax::line(lang, std::string_view(doc.text).substr(at, end - at), carry, spans);
            if (static_cast<int>(end - at) > widest) {
                widest = static_cast<int>(end - at);
                doc.widest = static_cast<int>(doc.lines.size()) - 1;
            }
            at = end + 1;
        }
        doc.lines.push_back(static_cast<int>(doc.text.size()) + 1);
        return doc;
    }

    // what git tracks or would track: the project's own ignore rules, for free. nullopt
    // when the folder is not a repository (or, on a host, git is not there)
    std::optional<std::vector<std::string>> gitFiles(const std::string& host, const std::string& cwd) {
        if (host.empty()) { // libgit2
            return Git::Local::files(cwd, maxIndexed);
        }
        std::vector<std::string> out;
        Ssh::Error sshError;
        const auto session = Ssh::session(host, "", sshError);
        std::string quoted = "'";
        for (const char c : cwd) {
            quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
        std::string error;
        auto lines = session ? session->exec("cd " + quoted + "' && git ls-files --cached --others --exclude-standard",
                                             nullptr, error)
                             : nullptr;
        if (!lines) {
            return std::nullopt;
        }
        for (std::string line; out.size() < maxIndexed && lines->readLine(line);) {
            out.push_back(line);
        }
        return out.empty() ? std::nullopt : std::optional(out); // not a repository: nothing printed
    }

    // a folder that is not a repository, on a host: one find over ssh instead of a listing per folder.
    // shortcut: eight levels, no ignore rules beyond the usual build folders
    std::optional<std::vector<std::string>> findFiles(const std::string& host, const std::string& cwd) {
        Ssh::Error sshError;
        const auto session = Ssh::session(host, "", sshError);
        std::string quoted = "'";
        for (const char c : cwd) {
            quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
        }
        std::string error;
        auto lines = session ? session->exec("cd " + quoted +
                                                 "' && find . -maxdepth 8 \\( -name .git -o -name node_modules -o -name build -o "
                                                 "-name dist -o -name target -o -name .venv -o -name __pycache__ \\) -prune -o "
                                                 "-type f -print 2>/dev/null | head -n 20000",
                                             nullptr, error)
                             : nullptr;
        if (!lines) {
            return std::nullopt;
        }
        std::vector<std::string> out;
        for (std::string line; lines->readLine(line);) {
            out.push_back(line.starts_with("./") ? line.substr(2) : line);
        }
        return out;
    }

    // every file under cwd: git's list when there is one, else a walk, nearest first
    // shortcut: the walk has no ignore rules and stops at 20000 files
    Files::Listing index(const std::string& host, const std::string& cwd, int epoch) {
        Files::Listing out;
        out.epoch = epoch;
        const double began = trace::nowMs();
        const auto done = [&](const char* via) {
            trace::event("files.index", std::format("host={} via={} files={} ms={:.0f}", host.empty() ? "local" : host, via,
                                                    out.entries.size(), trace::nowMs() - began));
            return out;
        };
        if (auto tracked = gitFiles(host, cwd)) {
            for (auto& path : *tracked) {
                out.entries.push_back({std::move(path), false});
            }
            return done("git");
        }
        if (!host.empty()) {
            if (auto found = findFiles(host, cwd)) {
                for (auto& path : *found) {
                    out.entries.push_back({std::move(path), false});
                }
                return done("find");
            }
        }
        std::deque<std::string> todo{""};
        // counted too: links can make a loop of folders with no file in it
        for (size_t seen = 0; !todo.empty() && out.entries.size() < maxIndexed && seen < maxIndexed; ++seen) {
            const std::string dir = std::move(todo.front());
            todo.pop_front();
            std::string error;
            for (auto& entry : list(host, under(cwd, dir), error)) {
                if (entry.name == ".git") {
                    continue;
                }
                std::string path = dir.empty() ? entry.name : dir + "/" + entry.name;
                if (entry.dir) {
                    todo.push_back(std::move(path));
                } else {
                    out.entries.push_back({std::move(path), false});
                }
            }
        }
        return done("walk");
    }

    // one row of the tree; true when clicked
    bool row(const std::string& path, const char* icon, const std::string& name, int depth, bool selected,
             const char* dimTail = nullptr) {
        const Colors colors = themeColors();
        const bool dim = name.starts_with(".");
        const float x = 8 + static_cast<float>(depth) * 14;
        const bool clicked = ImGui::Selectable(("##" + path).c_str(), selected);
        ImGui::SameLine(x);
        ImGui::TextColored(colors.overlay1, "%s", icon);
        ImGui::SameLine(x + 22);
        ImGui::TextColored(dim ? colors.overlay1 : colors.text, "%s", name.c_str());
        if (dimTail && *dimTail) {
            ImGui::SameLine();
            ImGui::TextColored(colors.overlay0, "%s", dimTail);
        }
        return clicked;
    }

    // the loaded part of the tree under dir; opened: the file that was clicked
    void tree(Files& f, const std::string& dir, int depth, std::string& opened) {
        const Colors colors = themeColors();
        const auto it = f.dirs.find(dir);
        const float x = 8 + static_cast<float>(depth) * 14 + 22;
        if (it == f.dirs.end() || !it->second.error.empty()) {
            ImGui::SetCursorPosX(x);
            ImGui::TextColored(colors.overlay0, "%s", it == f.dirs.end() ? "Loading..." : it->second.error.c_str());
            return;
        }
        for (const auto& entry : it->second.entries) {
            if (entry.name == ".git") {
                continue;
            }
            const std::string path = dir.empty() ? entry.name : dir + "/" + entry.name;
            if (!entry.dir) {
                if (row(path, icon::file(), entry.name, depth, path == f.doc.path)) {
                    opened = path;
                }
                if (ImGui::IsItemHovered()) {
                    f.hoverDir = dir;
                    f.hoverFolder = false;
                }
                const int picked = imshell::NativeContextMenu(("##menu" + path).c_str(), [&] {
                    std::vector<imshell::NativeMenuItem> items{{.label = "History of this file", .id = 1, .icon = "clock.arrow.circlepath"}};
                    // a file on a host: a copy in ~/Downloads
                    if (!f.host.empty()) {
                        items.push_back({.label = "Download", .id = 2, .enabled = !f.downloadOp.isRunning(), .icon = "arrow.down.circle"});
                    }
                    return items;
                });
                if (picked == 1) {
                    f.historyOf = path;
                } else if (picked == 2) {
                    f.downloading = "Downloading " + entry.name + "...";
                    f.downloadOp.start([host = f.host, full = under(f.cwd, path), name = entry.name] {
                        return download(host, full, name);
                    });
                }
                continue;
            }
            const bool expanded = f.expanded.contains(path);
            const bool folderRow = row(path, expanded ? icon::folder_open() : icon::folder(), entry.name, depth, false);
            if (ImGui::IsItemHovered()) {
                f.hoverDir = path;
                f.hoverFolder = true;
                f.hoverMin = ImGui::GetItemRectMin();
                f.hoverMax = ImGui::GetItemRectMax();
            }
            if (folderRow) {
                if (expanded) {
                    f.expanded.erase(path);
                } else {
                    f.expanded.insert(path);
                }
            } else if (expanded) {
                tree(f, path, depth + 1, opened);
            }
        }
    }

    // the files whose path has the filter in it, as a flat list
    void matches(Files& f, std::string& opened) {
        const Colors colors = themeColors();
        if (!f.indexed) {
            ImGui::SetCursorPosX(8);
            ImGui::TextColored(colors.overlay0, "Looking...");
            return;
        }
        const std::string_view query = f.filter;
        std::vector<const std::string*> found;
        for (const auto& entry : f.index.entries) {
            if (!std::ranges::search(entry.name, query, [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) ==
                           std::tolower(static_cast<unsigned char>(b));
                }).empty()) {
                found.push_back(&entry.name);
            }
        }
        if (found.empty()) {
            ImGui::SetCursorPosX(8);
            ImGui::TextColored(colors.overlay0, "Nothing found");
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(found.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const std::string& path = *found[i];
                const size_t slash = path.rfind('/');
                const std::string folder = slash == std::string::npos ? "" : path.substr(0, slash);
                if (row(path, icon::file(), path.substr(slash + 1), 0, path == f.doc.path, folder.c_str())) {
                    opened = path;
                }
            }
        }
    }

    // the file in imshell's editor, read-only: line numbers, selection, copy, find
    void code(Files& f) {
        if (f.shownPath != f.doc.path || f.shownRev != f.docRev) {
            const Syntax::Lang lang = Syntax::langOf(fs::path(f.doc.path).filename().string());
            f.editor.SetReadOnly(true);
            f.editor.SetShowLineNumbers(true);
            f.editor.SetHighlighter(codeColors(lang));
            f.editor.SetText(f.doc.text);
            f.shownPath = f.doc.path;
            f.shownRev = f.docRev;
        }
        f.editor.SetWordWrap(f.wrap);
        f.editor.Render("##code", ImVec2(0, 0));
    }
} // namespace

std::vector<std::string> projectFiles(const std::string& host, const std::string& cwd) {
    std::vector<std::string> out;
    for (auto& entry : index(host, cwd, 0).entries) {
        out.push_back(std::move(entry.name));
    }
    return out;
}

void App::showFile(const std::string& path) {
    files.want = path;
    files.open = true;
    files.treeOver = false;
    files.tab = 0;
}

void App::filesPoll() {
    Files& f = files;
    f.listOp.check([&](Files::Listing got) {
        if (got.epoch == f.epoch) {
            f.dirs[got.dir] = std::move(got);
        }
    });
    f.indexOp.check([&](Files::Listing got) {
        if (got.epoch == f.epoch) {
            f.index = std::move(got);
            f.indexed = true;
        }
    });
    f.downloadOp.check([&](std::string note) {
        f.downloading.clear();
        const bool good = note.starts_with("Saved to ") || note.starts_with("Uploaded");
        ui::Toast(note.c_str(), good ? ui::Tone::Success : ui::Tone::Danger, 8);
        if (f.uploadDir) {
            f.dirs.erase(*std::exchange(f.uploadDir, std::nullopt)); // listed again with the new file
            f.indexed = false;
        }
    });
    f.readOp.check([&](Files::Doc got) {
        if (got.epoch == f.epoch) {
            const bool again = f.doc.path == got.path; // read again after a change: the view stays where it is
            f.doc = std::move(got);
            ++f.docRev;
            f.picturePath.clear(); // a new read: its picture is uploaded again
            f.toTop = !again;
            // shown in the tree too
            for (size_t slash = f.doc.path.find('/'); slash != std::string::npos;
                 slash = f.doc.path.find('/', slash + 1)) {
                f.expanded.insert(f.doc.path.substr(0, slash));
            }
        }
    });
    if (!f.open || current < 0) {
        return;
    }
    const Thread& t = *data.threads[current];
    if (f.host != t.host || f.cwd != t.cwd || f.epoch == 0) {
        ++f.epoch;
        f.host = t.host;
        f.cwd = t.cwd;
        f.dirs.clear();
        f.expanded.clear();
        f.index = {};
        f.indexed = false;
        f.doc = {};
        f.picturePath.clear(); // a new read: its picture is uploaded again
        f.filter[0] = 0;
        f.treeOver = f.want.empty(); // a file asked for as the panel opens stays in front
    }
    // one at a time of each kind: a running one cannot be replaced
    if (!f.listOp.isRunning()) {
        std::optional<std::string> next;
        // a listing older than the last change under it is read again; the old one stays on screen meanwhile
        const auto gen = [&](const std::string& dir) {
            const auto it = f.dirGen.find(dir);
            return f.allGen + (it == f.dirGen.end() ? 0 : it->second);
        };
        const auto stale = [&](const std::string& dir) {
            const auto it = f.dirs.find(dir);
            return it == f.dirs.end() || it->second.gen != gen(dir);
        };
        if (stale("")) {
            next = "";
        }
        for (const auto& dir : f.expanded) {
            if (!next && stale(dir)) {
                next = dir;
            }
        }
        if (next) {
            f.listOp.start([host = f.host, cwd = f.cwd, dir = *next, epoch = f.epoch, gen = gen(*next)] {
                Files::Listing out;
                out.epoch = epoch;
                out.gen = gen;
                out.dir = dir;
                out.entries = list(host, under(cwd, dir), out.error);
                return out;
            });
        }
    }
    if (f.filter[0] && !f.indexed && !f.indexOp.isRunning()) {
        f.indexOp.start([host = f.host, cwd = f.cwd, epoch = f.epoch] { return index(host, cwd, epoch); });
    }
    if (!f.want.empty() && !f.readOp.isRunning()) {
        f.readOp.start([host = f.host, cwd = f.cwd, path = std::exchange(f.want, {}), epoch = f.epoch] {
            return read(host, cwd, path, epoch);
        });
    }
}

bool App::filesPanel(Thread& t, bool beside) {
    Files& f = files;
    bool released = false;
    const Colors colors = themeColors();
    const CoverFirstFrame cover(f.settle.first(), ImGui::GetContentRegionAvail()); // the panels are laid out as it opens
    ImGui::BeginChild("files");
    if (f.tab == 1) {
        // the open thread's folder, read again when it is another one
        if (dock.host != t.host || dock.cwd != t.cwd) {
            dock.list.clear();
            dock.lines.clear();
            dock.diffFor.clear();
            dock.selected = -1;
            dock.pushed = false;
            dock.said.clear();
            dock.host = t.host;
            dock.cwd = t.cwd;
            dock.reload = true;
        }
        changesDraw(dock, true);
        ImGui::EndChild();
        return released;
    }
    // one view at a time in the same panel: the tree, or the file with a way back
    (void)beside;
    const bool showTree = f.treeOver || (f.doc.path.empty() && f.want.empty() && !f.readOp.isRunning());
    std::string opened;

    const auto fileView = [&] {
        if (f.doc.path.empty()) {
            // asked for and on its way: still the viewer, with its way back
            const float button = ImGui::GetFrameHeight();
            if (imshell::IconButton(icon::arrow_left(), imshell::ButtonVariant::Secondary, ImVec2(button, button))) {
                f.treeOver = true;
            }
            if (ImGui::IsItemHovered()) {
                tip("Back to files");
            }
            ImGui::TextColored(colors.overlay1, "Opening the file...");
        } else {
            // one row: the way back, then project > path/to/file, cut from the left so the file name stays
            const float button = ImGui::GetFrameHeight();
            if (imshell::IconButton(icon::arrow_left(), imshell::ButtonVariant::Secondary, ImVec2(button, button))) {
                f.treeOver = true;
            }
            if (ImGui::IsItemHovered()) {
                tip("Back to files");
            }
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            const std::string project = fs::path(t.projectDir()).filename().string();
            const float room = ImGui::GetContentRegionAvail().x - button - ImGui::GetStyle().ItemSpacing.x; // the wrap toggle sits at the right
            const float gap = ImGui::GetStyle().ItemSpacing.x;
            const auto width = [](const std::string& s) { return ImGui::CalcTextSize(s.c_str()).x; };
            const float whole = width(project) + gap + width(icon::chevron_right()) + gap + width(f.doc.path);
            if (whole <= room) {
                const size_t slash = f.doc.path.rfind('/');
                ImGui::TextColored(colors.subtext0, "%s", project.c_str());
                ImGui::SameLine();
                ImGui::TextColored(colors.overlay0, "%s", icon::chevron_right());
                ImGui::SameLine();
                ImGui::TextColored(colors.subtext0, "%s", f.doc.path.substr(0, slash + 1).c_str());
                ImGui::SameLine(0, 0);
                ImGui::TextUnformatted(f.doc.path.c_str() + slash + 1);
            } else {
                // too long: the project goes, then the folders from the left, then the file name's own start
                std::string shown = f.doc.path;
                while (width("..." + shown) > room && shown.size() > 1) {
                    size_t next = 1; // a whole character
                    while (next < shown.size() && (static_cast<unsigned char>(shown[next]) & 0xC0) == 0x80) {
                        ++next;
                    }
                    shown.erase(0, next);
                }
                shown = "..." + shown;
                const size_t slash = shown.rfind('/');
                ImGui::TextColored(colors.subtext0, "%s", shown.substr(0, slash == std::string::npos ? 0 : slash + 1).c_str());
                if (slash != std::string::npos) {
                    ImGui::SameLine(0, 0);
                }
                ImGui::TextUnformatted(shown.c_str() + (slash == std::string::npos ? 0 : slash + 1));
            }
            if (f.doc.image.empty()) {
                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - button);
                if (imshell::IconButton(icon::align_left(), f.wrap ? imshell::ButtonVariant::Primary : imshell::ButtonVariant::Secondary,
                                        ImVec2(button, button))) {
                    f.wrap = !f.wrap;
                }
                if (ImGui::IsItemHovered()) {
                    tip(f.wrap ? "Wrap long lines: on" : "Wrap long lines: off");
                }
            }
            if (!f.doc.note.empty()) {
                ImGui::TextColored(colors.yellow, "%s", f.doc.note.c_str());
            }
            ImGui::Spacing();
            if (!f.doc.image.empty()) {
                if (f.picturePath != f.doc.path) {
                    f.picturePath = f.doc.path;
                    f.picture = imshell::LoadTexture(reinterpret_cast<const uint8_t*>(f.doc.image.data()),
                                                     f.doc.image.size(), upload, &f.pictureWidth, &f.pictureHeight);
                }
                if (f.picture && f.pictureWidth > 0) {
                    // whole in the panel, never larger than it is
                    ImVec2 room = ImGui::GetContentRegionAvail();
                    room.y -= ImGui::GetTextLineHeightWithSpacing(); // the size line below it
                    const float scale = std::min({1.0f, room.x / static_cast<float>(f.pictureWidth),
                                                  room.y / static_cast<float>(f.pictureHeight)});
                    ImGui::Image(f.picture, ImVec2(static_cast<float>(f.pictureWidth) * scale,
                                                   static_cast<float>(f.pictureHeight) * scale));
                    ImGui::TextColored(colors.overlay0, "%d x %d", f.pictureWidth, f.pictureHeight);
                } else {
                    ImGui::TextColored(colors.yellow, "This picture could not be decoded (damaged, or larger than 64 million pixels).");
                }
            } else if (f.doc.lines.size() > 1) {
                code(f);
            }
        }
    };
    const auto treeView = [&] {
        f.overTree = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        f.hoverDir.clear(); // over empty space a drop goes to the project folder
        f.hoverFolder = false;
        f.treeMin = ImGui::GetWindowPos();
        f.treeMax = ImVec2(f.treeMin.x + ImGui::GetWindowWidth(), f.treeMin.y + ImGui::GetWindowHeight());
        if constexpr (kFileSearch) {
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##filter", icon::label(icon::magnifying_glass(), "  Search files").c_str(), f.filter, sizeof(f.filter));
            ImGui::Spacing();
        }
        ImGui::BeginChild("rows");
        if (std::exchange(f.restoreScroll, false)) {
            ImGui::SetScrollY(f.treeScroll);
        }
        if (f.filter[0]) {
            matches(f, opened);
        } else {
            tree(f, "", 0, opened);
        }
        f.treeScroll = ImGui::GetScrollY();
        ImGui::EndChild();
    };
    // esc (nothing being typed, no terminal to take it) or cmd+[ goes back to the tree
    if (!showTree && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive() &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        ((!terminalOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ||
         (ImGui::GetIO().KeySuper && ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false)))) {
        f.treeOver = true;
    }
    if (!showTree) {
        f.restoreScroll = true;
    }
    if (showTree) {
        ImGui::BeginChild("tree", ImVec2(0, 0), ImGuiChildFlags_Borders);
        treeView();
        ImGui::EndChild();
    } else {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 6));
        ImGui::BeginChild("file", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PopStyleVar();
        fileView();
        ImGui::EndChild();
    }
    ImGui::EndChild();
    if (!opened.empty()) {
        showFile(opened);
    }
    if (!files.historyOf.empty()) {
        if (current >= 0) {
            graphOpen(*data.threads[current], files.historyOf);
        }
        files.historyOf.clear();
    }
    return released;
}

// files dropped on the window, placed after the frame is drawn (it knows what is under the pointer):
// on the tree, copied into the folder there (uploaded on a host); anywhere else, attached to the
// next message, which uploads them to a host itself
void App::handleDrops() {
    if (dropped.empty()) {
        return;
    }
    Files& f = files;
    auto paths = std::exchange(dropped, {});
    trace::act("drop", std::format("files={} target={}", paths.size(), f.open && f.overTree && current >= 0 && f.tab == 0 ? "file-tree" : "conversation"));
    if (f.open && f.overTree && current >= 0 && f.tab == 0 && !f.downloadOp.isRunning()) {
        f.uploadDir = f.hoverDir;
        f.downloading = "Uploading " + fs::path(paths.front()).filename().string() + (paths.size() > 1 ? " and more..." : "...");
        f.downloadOp.start([host = f.host, dir = under(f.cwd, f.hoverDir), rel = f.hoverDir, paths = std::move(paths)] {
            return copyIn(host, dir, rel, paths);
        });
        return;
    }
    attachments.insert(attachments.end(), paths.begin(), paths.end());
    focusInput = true;
}

// files dragged over the window (imshell moves the pointer with the drag, so the hover state used for the
// drop is already right): an outline on the tree, and on its folder row, or on the message box
void App::dropIndicator() {
    if (!imshell::DragActive()) {
        return;
    }
    const Colors colors = themeColors();
    const Files& f = files;
    const bool tree = f.open && f.overTree && current >= 0 && f.tab == 0 && !f.downloadOp.isRunning();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const auto mark = [&](ImVec2 min, ImVec2 max, float rounding, const std::string& label) {
        ImVec4 fill = colors.blue;
        fill.w = 0.14f;
        draw->AddRectFilled(min, max, ImGui::GetColorU32(fill), rounding);
        draw->AddRect(min, max, ImGui::GetColorU32(colors.blue), rounding, 2.0f);
        if (!label.empty()) {
            const float wrap = max.x - min.x - Theme::Spacing::L * 2;
            const ImVec2 size = ImGui::CalcTextSize(label.c_str(), nullptr, false, wrap);
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(min.x + (max.x - min.x - size.x) * 0.5f, min.y + (max.y - min.y - size.y) * 0.5f),
                          ImGui::GetColorU32(colors.text), label.c_str(), nullptr, wrap);
        }
    };
    if (tree) {
        if (f.hoverFolder) {
            mark(ImVec2(f.treeMin.x + Theme::Spacing::S, f.hoverMin.y), ImVec2(f.treeMax.x - Theme::Spacing::S, f.hoverMax.y), Round::Row, "");
        }
        // the label sits at the bottom of the panel, out of the rows' way
        mark(f.treeMin, f.treeMax, Round::Panel, "");
        const std::string label = f.hoverDir.empty() ? "Drop to add to the project folder" : "Drop to add to " + f.hoverDir;
        const float wrap = f.treeMax.x - f.treeMin.x - Theme::Spacing::L * 2;
        const ImVec2 size = ImGui::CalcTextSize(label.c_str(), nullptr, false, wrap);
        const ImVec2 at(f.treeMin.x + (f.treeMax.x - f.treeMin.x - size.x) * 0.5f, f.treeMax.y - size.y - Theme::Spacing::L);
        draw->AddRectFilled(ImVec2(at.x - Theme::Spacing::M, at.y - Theme::Spacing::S), ImVec2(at.x + size.x + Theme::Spacing::M, at.y + size.y + Theme::Spacing::S),
                            ImGui::GetColorU32(colors.surface0), Round::Row);
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), at, ImGui::GetColorU32(colors.text), label.c_str(), nullptr, wrap);
    } else if (composerFrame == ImGui::GetFrameCount()) {
        mark(composerMin, composerMax, Round::Panel, "Drop to attach");
    }
}

// a card over the window's bottom right while a download or upload runs: no layout space, and the
// result then replaces it as a toast in the same corner
void App::transferCard() {
    if (files.downloading.empty()) {
        return;
    }
    const Colors colors = themeColors();
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = Theme::Spacing::L, pad = Theme::Spacing::M + Theme::Spacing::S;
    const float width = std::min(320.0f, vp->WorkSize.x - margin * 2);
    const ImVec2 text = ImGui::CalcTextSize(files.downloading.c_str(), nullptr, false, width - pad * 2);
    const ImVec2 size(width, text.y + pad * 2);
    const ImVec2 at(vp->WorkPos.x + vp->WorkSize.x - margin - width, vp->WorkPos.y + vp->WorkSize.y - margin - size.y);
    ImDrawList* draw = ImGui::GetForegroundDrawList(vp);
    draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(colors.mantle), Theme::Radius::Lg);
    draw->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(colors.surface1), Theme::Radius::Lg);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + pad, at.y + pad), ImGui::GetColorU32(colors.text),
                  files.downloading.c_str(), nullptr, width - pad * 2);
}

// the shown thread's folder is watched; what changed in it marks the tree, the open file and git stale
void App::watchPoll() {
    const Thread* t = current >= 0 && current < static_cast<int>(data.threads.size()) ? data.threads[current].get() : nullptr;
    const std::string key = t ? t->host + "\n" + t->cwd : "";
    if (key != watchKey) {
        folderWatch.reset(); // does not wait for a host's reader
        watchKey = key;
        if (t) {
            folderWatch = std::make_unique<FolderWatch>(t->host, t->cwd, [] { AcpHost::wake(); });
        }
    }
    // a link that dropped and came back leaves the old reader on a dead channel: it is replaced even when it has not noticed
    if (t && !t->host.empty()) {
        const bool up = Ssh::connected(t->host);
        if (up && !std::exchange(watchLinkUp, up) && folderWatch) {
            trace::event("watch.restart", t->host + " " + t->cwd + " (link back)");
            folderWatch = std::make_unique<FolderWatch>(t->host, t->cwd, [] { AcpHost::wake(); });
        }
        watchLinkUp = up;
    }
    // a host's watch ends with its ssh link (or when no helper could start): a new one, once the link is back, not more than every 10 s
    if (folderWatch && t && !t->host.empty() && folderWatch->ended() && Ssh::connected(t->host)) {
        const auto now = std::chrono::steady_clock::now();
        if (now - watchRetriedAt >= std::chrono::seconds(10)) {
            watchRetriedAt = now;
            trace::event("watch.restart", t->host + " " + t->cwd);
            folderWatch = std::make_unique<FolderWatch>(t->host, t->cwd, [] { AcpHost::wake(); });
        }
    }
    if (!folderWatch) {
        return;
    }
    FolderChanges changes = folderWatch->take();
    if (!changes.any()) {
        return;
    }
    trace::event("watch.changes", std::format("dirs={} files={} git={} all={}", changes.dirs.size(), changes.files.size(), changes.git, changes.all));
    Files& f = files;
    if (f.host == t->host && f.cwd == t->cwd) {
        if (changes.all) {
            ++f.allGen;
        }
        for (const auto& dir : changes.dirs) {
            ++f.dirGen[dir];
        }
        if (changes.all || !changes.dirs.empty()) {
            f.indexed = false; // the filter's list of every file
        }
        // the open file, read again (not while one is being read)
        if (!f.doc.path.empty() && f.want.empty() && !f.readOp.isRunning() && (changes.all || changes.files.contains(f.doc.path))) {
            f.want = f.doc.path;
        }
    }
    gitDirty = true;
    dock.reload = true;
}

#include "paste.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>

namespace fs = std::filesystem;

PasteResult attachmentsFromClipboard(const std::vector<imshell::Clipboard::Item>& items, const fs::path& tempDir) {
    PasteResult out;
    // a picture copied from an app can come with a file reference beside it: the picture is what was copied.
    // copied files never carry a picture without their path
    const bool picture = std::ranges::any_of(items, [](const auto& item) { return item.has("image/png") && item.file().empty(); });
    for (const auto& item : items) {
        for (const auto& [type, bytes] : item.data) {
            if (out.kinds.find(type) == std::string::npos) {
                out.kinds += (out.kinds.empty() ? "" : ",") + type;
            }
        }
        if (const std::string file = item.file(); !file.empty()) {
            if (picture) {
                continue;
            }
            std::error_code ec;
            const std::string name = fs::path(file).filename().string();
            if (fs::is_directory(file, ec)) {
                out.notes.push_back("A folder cannot be attached: " + name);
            } else if (!fs::exists(file, ec)) {
                out.notes.push_back("Could not find " + name);
            } else {
                out.files.push_back(file);
            }
        } else if (item.has("image/png")) {
            out.image = true;
            std::error_code ec;
            fs::create_directories(tempDir, ec);
            const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
            const auto png = tempDir / std::format("pasted-{}-{}.png", stamp, out.files.size());
            if (std::ofstream(png, std::ios::binary) << item.get("image/png")) {
                out.files.push_back(png.string());
            } else {
                out.notes.push_back("Could not save the pasted picture");
            }
        }
    }
    return out;
}

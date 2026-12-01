#pragma once

#include "imshell/clipboard.hpp"
#include <filesystem>
#include <string>
#include <vector>

// what a paste into the composer attaches, from the clipboard's items: copied files as they are (several items =
// several files; a folder or a missing file is left out with a note), a picture saved as a png under tempDir.
// copied files win over a picture that came with a path (an app's temporary file) and over any text beside them
struct PasteResult {
    std::vector<std::string> files; // what to attach
    std::vector<std::string> notes; // short messages for the user: what could not be attached
    std::string kinds;              // the formats seen, for the trace
    bool image = false;             // a picture was among them
};

PasteResult attachmentsFromClipboard(const std::vector<imshell::Clipboard::Item>& items, const std::filesystem::path& tempDir);

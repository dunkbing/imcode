#pragma once

#include <algorithm>
#include <cctype>
#include <string>

// the scheme of a link, lower case: letters, digits, + - . before the first colon. empty for a path, a bare name,
// "main.cpp:42" (a line number), "C:\dir" (a drive) or an anchor: none of those are web links
inline std::string linkScheme(const std::string& url) {
    const size_t colon = url.find(':');
    if (colon == std::string::npos || colon < 2 || colon + 1 >= url.size() || std::isdigit(static_cast<unsigned char>(url[colon + 1])) ||
        !std::isalpha(static_cast<unsigned char>(url[0])) ||
        !std::ranges::all_of(url.substr(0, colon), [](unsigned char c) { return std::isalnum(c) || c == '+' || c == '-' || c == '.'; })) {
        return {};
    }
    std::string scheme = url.substr(0, colon);
    std::ranges::transform(scheme, scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return scheme;
}

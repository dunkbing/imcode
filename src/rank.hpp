#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

// ranks file paths against what was typed: the file name before the folders, whole before part,
// letters in order before letters scattered, and one slip (a missing, extra or swapped letter) still matches
namespace Rank {
    inline std::string lower(std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    // q is in s, in order: the letters skipped between its first and last; -1 when it is not
    inline int gaps(const std::string& s, const std::string& q) {
        size_t at = 0, first = std::string::npos, last = 0;
        for (const char c : q) {
            at = s.find(c, at);
            if (at == std::string::npos) {
                return -1;
            }
            first = first == std::string::npos ? at : first;
            last = at++;
        }
        return static_cast<int>(last - first + 1 - q.size());
    }

    // edits between a and b, a swap of neighbours counting as one
    inline int edits(const std::string& a, const std::string& b) {
        std::vector<std::vector<int>> d(a.size() + 1, std::vector<int>(b.size() + 1));
        for (size_t i = 0; i <= a.size(); ++i) {
            d[i][0] = static_cast<int>(i);
        }
        for (size_t j = 0; j <= b.size(); ++j) {
            d[0][j] = static_cast<int>(j);
        }
        for (size_t i = 1; i <= a.size(); ++i) {
            for (size_t j = 1; j <= b.size(); ++j) {
                d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (a[i - 1] != b[j - 1])});
                if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                    d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
                }
            }
        }
        return d[a.size()][b.size()];
    }

    // higher is better; below 0 = no match; an empty query matches everything equally
    inline double score(const std::string& path, const std::string& query) {
        if (query.empty()) {
            return 0;
        }
        const std::string p = lower(path), q = lower(query);
        const size_t slash = p.rfind('/');
        const std::string name = slash == std::string::npos ? p : p.substr(slash + 1);
        double s = -1;
        if (name == q) {
            s = 1000;
        } else if (name.starts_with(q)) {
            s = 800 - static_cast<double>(name.size() - q.size()) * 0.5;
        } else if (const size_t at = name.find(q); at != std::string::npos) {
            s = 600 - static_cast<double>(at);
        } else if (const size_t where = p.find(q); where != std::string::npos) {
            s = 400 - static_cast<double>(where) * 0.1;
        } else if (const int g = gaps(name, q); g >= 0) {
            s = 300 - g;
        } else if (const int h = gaps(p, q); h >= 0) {
            s = 150 - h * 0.5;
        } else if (q.size() >= 4) {
            // one slip, against the start of the name, as long as what was typed or a letter off
            for (const size_t len : {q.size(), q.size() - 1, q.size() + 1}) {
                if (len <= name.size() && edits(q, name.substr(0, len)) <= 1) {
                    s = 100;
                    break;
                }
            }
        }
        return s < 0 ? -1 : std::max(0.001, s - static_cast<double>(p.size()) * 0.01);
    }
} // namespace Rank

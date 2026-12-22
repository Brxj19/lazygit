#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ui {

// How well `text` matches `query`: 0 whole text, 1 start of a word, 2 anywhere,
// 3 only as scattered letters, -1 not at all
inline int fuzzy_rank(std::string_view text, std::string_view query) {
    auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    const std::string t = lower(text), q = lower(query);
    if (t == q) return 0;
    int best = -1;
    for (size_t at = t.find(q); at != std::string::npos; at = t.find(q, at + 1)) {
        if (at == 0 || !std::isalnum(static_cast<unsigned char>(t[at - 1]))) return 1;
        best = 2;
    }
    if (best == 2) return 2;
    size_t i = 0;
    for (char c : t) if (i < q.size() && c == q[i]) ++i;
    return i == q.size() ? 3 : -1;
}

// Indices of matching items, best first: Enter runs the first one, so a scattered match
// must never come before a real one. Each item may have several texts.
inline std::vector<int> fuzzy_filter(const std::vector<std::vector<std::string_view>>& items,
                                     std::string_view query) {
    std::vector<std::pair<int, int>> found;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        int best = query.empty() ? 0 : -1;
        if (!query.empty()) {
            for (auto text : items[static_cast<size_t>(i)]) {
                int r = fuzzy_rank(text, query);
                if (r >= 0 && (best < 0 || r < best)) best = r;
            }
        }
        if (best >= 0) found.push_back({best, i});
    }
    std::sort(found.begin(), found.end());
    std::vector<int> out;
    for (auto& f : found) out.push_back(f.second);
    return out;
}

} // namespace ui

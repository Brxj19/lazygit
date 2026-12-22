#pragma once

#include "diff/highlighter.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace git {

struct DiffLine {
    enum class Kind { Context, Add, Del, HunkHeader, FileHeader, Info };
    Kind kind = Kind::Context;
    int old_line = 0;
    int new_line = 0;
    int hunk_index = -1;
    int raw_in_hunk = -1; // Index inside Hunk::raw_lines for exact single-line staging
    std::string text;
    diff::ByteRange word_hl{};
    diff::Language lang = diff::Language::Plain;

    bool is_change() const { return kind == Kind::Add || kind == Kind::Del; }
};

struct HunkLine {
    char kind = ' '; // ' ', '+' or '-'
    std::string text; // Exact bytes, including any '\r'
    bool eol = true;  // False for the last line of a file without a final newline

    std::string bytes() const { return eol ? text + '\n' : text; }
};

struct Hunk {
    std::string header;
    int old_start = 1;
    int new_start = 1;
    int added = 0;
    int removed = 0;
    bool staged = false;
    bool new_file = false;
    bool deleted_file = false;
    std::vector<HunkLine> raw_lines;
};

// One file's part of a unified diff
struct FilePatch {
    std::string path;
    int additions = 0;
    int deletions = 0;
    std::vector<Hunk> hunks;
    std::vector<DiffLine> lines;
};

// Splits text into lines, each keeping its own '\n' (the last one may not have any)
inline std::vector<std::string> split_lines_keep_eol(std::string_view s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t nl = s.find('\n', i);
        size_t end = (nl == std::string_view::npos) ? s.size() : nl + 1;
        out.emplace_back(s.substr(i, end - i));
        i = end;
    }
    return out;
}

// Decodes git's C-style quoting ("a/\303\251 \"x\"") when present
inline std::string unquote_path(std::string_view s) {
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') return std::string(s);
    s = s.substr(1, s.size() - 2);
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) { out += s[i]; continue; }
        char c = s[++i];
        switch (c) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'a': out += '\a'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'v': out += '\v'; break;
            default:
                if (c >= '0' && c <= '7') {
                    int v = 0, n = 0;
                    while (n < 3 && i < s.size() && s[i] >= '0' && s[i] <= '7') {
                        v = v * 8 + (s[i] - '0');
                        ++i; ++n;
                    }
                    --i;
                    out += static_cast<char>(v);
                } else {
                    out += c;
                }
        }
    }
    return out;
}

inline void compute_line_pair_highlights(std::vector<DiffLine>& lines) {
    using Kind = DiffLine::Kind;
    size_t i = 0;
    while (i < lines.size()) {
        if (lines[i].kind != Kind::Del) { ++i; continue; }
        size_t del_start = i;
        while (i < lines.size() && lines[i].kind == Kind::Del) ++i;
        size_t add_start = i;
        while (i < lines.size() && lines[i].kind == Kind::Add) ++i;
        size_t pairs = std::min(add_start - del_start, i - add_start);
        for (size_t p = 0; p < pairs; ++p) {
            auto [dr, ar] = diff::compute_word_diff(lines[del_start + p].text, lines[add_start + p].text);
            lines[del_start + p].word_hl = dr;
            lines[add_start + p].word_hl = ar;
        }
    }
}

// Parses `git diff` / `git show` output. Hunk bodies are read by the line counts in their
// "@@" header, so content that looks like a diff header (a removed "-- comment") is safe.
inline std::vector<FilePatch> parse_patch(std::string_view raw, bool staged) {
    using Kind = DiffLine::Kind;
    std::vector<FilePatch> files;
    bool new_file = false, deleted_file = false;
    int old_left = 0, new_left = 0, old_ln = 0, new_ln = 0;
    diff::Language lang = diff::Language::Plain;

    auto info = [&](std::string text) {
        files.back().lines.push_back({Kind::Info, 0, 0, -1, -1, std::move(text), {}, lang});
    };
    auto set_path = [&](std::string p) {
        lang = diff::detect_language(p);
        files.back().path = std::move(p);
    };
    auto starts = [](std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; };

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        size_t end = (nl == std::string_view::npos) ? raw.size() : nl;
        std::string_view line = raw.substr(pos, end - pos);
        pos = end + 1;

        if (!files.empty() && !files.back().hunks.empty()) {
            FilePatch& fp = files.back();
            Hunk& hk = fp.hunks.back();
            if (starts(line, "\\")) {
                if (!hk.raw_lines.empty()) hk.raw_lines.back().eol = false;
                continue;
            }
            if (old_left > 0 || new_left > 0) {
                char k = line.empty() ? ' ' : line[0];
                std::string text(line.empty() ? line : line.substr(1));
                std::string shown = text;
                if (!shown.empty() && shown.back() == '\r') shown.pop_back();
                int hi = static_cast<int>(fp.hunks.size()) - 1;
                int ri = static_cast<int>(hk.raw_lines.size());
                if (k == '+') {
                    fp.lines.push_back({Kind::Add, 0, new_ln++, hi, ri, std::move(shown), {}, lang});
                    --new_left; ++fp.additions; ++hk.added;
                } else if (k == '-') {
                    fp.lines.push_back({Kind::Del, old_ln++, 0, hi, ri, std::move(shown), {}, lang});
                    --old_left; ++fp.deletions; ++hk.removed;
                } else {
                    k = ' ';
                    fp.lines.push_back({Kind::Context, old_ln++, new_ln++, hi, ri, std::move(shown), {}, lang});
                    --old_left; --new_left;
                }
                hk.raw_lines.push_back({k, std::move(text), true});
                continue;
            }
        }

        if (starts(line, "diff --git ")) {
            files.emplace_back();
            new_file = deleted_file = false;
            // "a/X b/X": both halves are the same length unless this is a rename,
            // and renames carry an explicit "rename to" line.
            std::string_view rest = line.substr(11);
            if (rest.size() >= 3) {
                std::string b = unquote_path(rest.substr(rest.size() / 2 + 1));
                if (b.size() > 2) set_path(b.substr(2));
            }
        } else if (files.empty()) {
            continue;
        } else if (starts(line, "@@ ")) {
            Hunk h{};
            int o = 0, oc = 1, n = 0, nc = 1;
            std::string hs(line);
            const char* p = hs.c_str() + 3;
            if (std::sscanf(p, "-%d,%d", &o, &oc) < 1) continue;
            if (auto plus = hs.find('+'); plus != std::string::npos)
                std::sscanf(hs.c_str() + plus, "+%d,%d", &n, &nc);
            if (!hs.empty() && hs.back() == '\r') hs.pop_back();
            h.header = hs;
            h.old_start = o;
            h.new_start = n;
            h.staged = staged;
            h.new_file = new_file;
            h.deleted_file = deleted_file;
            old_ln = o; new_ln = n; old_left = oc; new_left = nc;
            files.back().hunks.push_back(std::move(h));
            files.back().lines.push_back({Kind::HunkHeader, 0, 0,
                static_cast<int>(files.back().hunks.size()) - 1, -1, std::move(hs), {}, lang});
        } else if (starts(line, "new file mode")) {
            new_file = true;
        } else if (starts(line, "deleted file mode")) {
            deleted_file = true;
        } else if (starts(line, "rename to ")) {
            set_path(unquote_path(line.substr(10)));
        } else if (starts(line, "rename from ")) {
            info("Renamed from " + unquote_path(line.substr(12)));
        } else if (starts(line, "old mode ")) {
            info("Mode was " + std::string(line.substr(9)));
        } else if (starts(line, "new mode ")) {
            info("Mode is now " + std::string(line.substr(9)));
        } else if (starts(line, "Binary files ")) {
            info("Binary file: no text diff");
        }
    }
    for (auto& f : files) compute_line_pair_highlights(f.lines);
    return files;
}

// Applies all or part of a hunk to `base` (the file's content in the index).
//   stage   (reverse = false): base is the hunk's old side
//   unstage (reverse = true):  base is the hunk's new side
// `picked(i)` says whether raw line i takes part. Returns nothing when `base` no longer
// matches the hunk, so a stale view can never write wrong content.
inline std::optional<std::string> apply_hunk(std::string_view base, const Hunk& h, bool reverse,
                                             const std::function<bool(int)>& picked) {
    const char keep = reverse ? '+' : '-'; // Lines that exist in base
    std::vector<std::string> lines = split_lines_keep_eol(base);

    size_t count = 0;
    for (const auto& l : h.raw_lines) if (l.kind == ' ' || l.kind == keep) ++count;
    int start = reverse ? h.new_start : h.old_start;
    // With zero lines on a side, git's start number is the line *before* the change
    size_t at = static_cast<size_t>(std::max(0, count == 0 ? start : start - 1));
    if (at + count > lines.size()) return std::nullopt;

    std::string out;
    auto emit = [&](const std::string& l) {
        if (!out.empty() && out.back() != '\n') out += '\n';
        out += l;
    };
    for (size_t i = 0; i < at; ++i) emit(lines[i]);

    size_t src = at;
    for (int i = 0; i < static_cast<int>(h.raw_lines.size()); ++i) {
        const HunkLine& l = h.raw_lines[static_cast<size_t>(i)];
        if (l.kind == ' ' || l.kind == keep) {
            if (lines[src] != l.bytes()) return std::nullopt;
            if (l.kind == ' ' || !picked(i)) emit(lines[src]);
            ++src;
        } else if (picked(i)) {
            emit(l.bytes());
        }
    }
    for (; src < lines.size(); ++src) emit(lines[src]);
    return out;
}

} // namespace git

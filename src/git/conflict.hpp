#pragma once

#include "git/patch.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace git {

enum class ConflictChoice : uint8_t {
    Unresolved,
    Ours,
    Theirs,
    Both, // For a whole-file conflict: keep the file as it is on disk
};

struct ConflictBlock {
    std::string ours_label;
    std::string theirs_label;
    // Lines keep their exact line endings
    std::vector<std::string> ours_lines;
    std::vector<std::string> base_lines; // Only with merge.conflictStyle=diff3/zdiff3
    std::vector<std::string> theirs_lines;
    ConflictChoice choice = ConflictChoice::Unresolved;
};

struct ConflictSegment {
    bool is_conflict = false;
    std::vector<std::string> plain_lines; // Valid when !is_conflict
    int block_index = -1;                 // Valid when is_conflict
};

struct ConflictDocument {
    std::string path;
    std::string source; // File content this document was parsed from
    std::vector<ConflictSegment> segments;
    std::vector<ConflictBlock> blocks;

    // Conflicts without markers (one side deleted the file, binary files, symlinks) are
    // resolved by choosing a whole version of the file.
    bool ours_exists = true;
    bool theirs_exists = true;
    ConflictChoice whole_choice = ConflictChoice::Unresolved;

    bool whole_file() const { return blocks.empty(); }

    int unresolved_count() const {
        if (whole_file()) return whole_choice == ConflictChoice::Unresolved ? 1 : 0;
        int n = 0;
        for (const auto& b : blocks) if (b.choice == ConflictChoice::Unresolved) ++n;
        return n;
    }

    bool all_resolved() const { return unresolved_count() == 0; }

    int next_unresolved(int from) const {
        int n = static_cast<int>(blocks.size());
        for (int i = 1; i <= n; ++i) {
            int b = (from + i) % n;
            if (blocks[static_cast<size_t>(b)].choice == ConflictChoice::Unresolved) return b;
        }
        return from;
    }

    // Carries choices over from an earlier parse when the file has not changed since
    void adopt_choices(const ConflictDocument& prev) {
        if (prev.path != path || prev.source != source || prev.blocks.size() != blocks.size()) return;
        for (size_t i = 0; i < blocks.size(); ++i) blocks[i].choice = prev.blocks[i].choice;
        whole_choice = prev.whole_choice;
    }

    static bool read_file(const std::string& full_path, std::string& out) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(full_path, ec))) return false;
        std::ifstream ifs(full_path, std::ios::binary);
        if (!ifs) return false;
        out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        return true;
    }

    // Git writes exactly seven marker characters, then a space and label or the line end.
    // Anything else (such as a "==========" heading) is content.
    static bool is_marker(std::string_view line, char c) {
        if (line.size() < 7) return false;
        for (size_t i = 0; i < 7; ++i) if (line[i] != c) return false;
        return line.size() == 7 || line[7] == ' ' || line[7] == '\n' || line[7] == '\r';
    }

    static bool has_markers(const std::string& content) {
        for (const auto& l : split_lines_keep_eol(content))
            if (is_marker(l, '<') || is_marker(l, '>')) return true;
        return false;
    }

    static ConflictDocument parse_file(const std::string& full_path, const std::string& rel_path) {
        ConflictDocument doc{};
        doc.path = rel_path;
        if (!read_file(full_path, doc.source)) return doc;
        if (doc.source.find('\0') != std::string::npos) return doc;

        enum class State { Plain, Ours, Base, Theirs };
        State st = State::Plain;
        std::vector<std::string> plain;
        ConflictBlock cur{};
        bool malformed = false;

        auto label = [](std::string_view line, const char* fallback) {
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
            return line.size() > 8 ? std::string(line.substr(8)) : std::string(fallback);
        };
        auto flush_plain = [&] {
            if (!plain.empty()) doc.segments.push_back({false, std::move(plain), -1});
            plain.clear();
        };

        for (auto& line : split_lines_keep_eol(doc.source)) {
            if (st == State::Plain && is_marker(line, '<')) {
                flush_plain();
                cur = ConflictBlock{};
                cur.ours_label = label(line, "Ours");
                st = State::Ours;
            } else if (st == State::Ours && is_marker(line, '|')) {
                st = State::Base;
            } else if ((st == State::Ours || st == State::Base) && is_marker(line, '=')) {
                st = State::Theirs;
            } else if (st == State::Theirs && is_marker(line, '>')) {
                cur.theirs_label = label(line, "Theirs");
                doc.segments.push_back({true, {}, static_cast<int>(doc.blocks.size())});
                doc.blocks.push_back(std::move(cur));
                st = State::Plain;
            } else if (st != State::Plain && is_marker(line, '<')) {
                malformed = true;
                break;
            } else {
                switch (st) {
                    case State::Plain:  plain.push_back(std::move(line)); break;
                    case State::Ours:   cur.ours_lines.push_back(std::move(line)); break;
                    case State::Base:   cur.base_lines.push_back(std::move(line)); break;
                    case State::Theirs: cur.theirs_lines.push_back(std::move(line)); break;
                }
            }
        }
        flush_plain();
        if (malformed || st != State::Plain) {
            // Half-edited markers: never guess, or part of the file would be lost
            doc.segments.clear();
            doc.blocks.clear();
        }
        return doc;
    }

    std::string resolved_content() const {
        std::string out;
        auto put = [&](const std::vector<std::string>& ls) { for (const auto& l : ls) out += l; };
        for (const auto& seg : segments) {
            if (!seg.is_conflict) { put(seg.plain_lines); continue; }
            const auto& b = blocks[static_cast<size_t>(seg.block_index)];
            if (b.choice == ConflictChoice::Ours || b.choice == ConflictChoice::Both) put(b.ours_lines);
            if (b.choice == ConflictChoice::Theirs || b.choice == ConflictChoice::Both) put(b.theirs_lines);
        }
        return out;
    }
};

} // namespace git

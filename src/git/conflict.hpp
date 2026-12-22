#pragma once

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace git {

enum class ConflictChoice : uint8_t {
    Unresolved,
    Ours,
    Theirs,
    Both,
};

struct ConflictBlock {
    std::string ours_label;
    std::string theirs_label;
    std::vector<std::string> ours_lines;
    std::vector<std::string> base_lines; // Optional (present when merge.conflictstyle=diff3/zdiff3)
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
    std::vector<ConflictSegment> segments;
    std::vector<ConflictBlock> blocks;

    int unresolved_count() const {
        int n = 0;
        for (const auto& b : blocks) {
            if (b.choice == ConflictChoice::Unresolved) ++n;
        }
        return n;
    }

    bool all_resolved() const { return !blocks.empty() && unresolved_count() == 0; }

    // Parses conflict markers (<<<<<<< / ||||||| / ======= / >>>>>>>) from disk
    static ConflictDocument parse_file(const std::string& full_path, const std::string& rel_path) {
        ConflictDocument doc{};
        doc.path = rel_path;

        std::ifstream ifs(full_path);
        if (!ifs) return doc;

        enum class State { Plain, Ours, Base, Theirs };
        State st = State::Plain;
        std::vector<std::string> plain_buf;
        ConflictBlock cur_block{};

        auto flush_plain = [&]() {
            if (!plain_buf.empty()) {
                doc.segments.push_back({false, std::move(plain_buf), -1});
                plain_buf.clear();
            }
        };

        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();

            if (st == State::Plain && line.rfind("<<<<<<<", 0) == 0) {
                flush_plain();
                cur_block = ConflictBlock{};
                cur_block.ours_label = line.size() > 8 ? line.substr(8) : "HEAD (Ours)";
                st = State::Ours;
            } else if (st == State::Ours && line.rfind("|||||||", 0) == 0) {
                st = State::Base;
            } else if ((st == State::Ours || st == State::Base) && line.rfind("=======", 0) == 0) {
                st = State::Theirs;
            } else if (st == State::Theirs && line.rfind(">>>>>>>", 0) == 0) {
                cur_block.theirs_label = line.size() > 8 ? line.substr(8) : "Incoming (Theirs)";
                int idx = static_cast<int>(doc.blocks.size());
                doc.blocks.push_back(std::move(cur_block));
                doc.segments.push_back({true, {}, idx});
                st = State::Plain;
            } else {
                switch (st) {
                    case State::Plain:  plain_buf.push_back(line); break;
                    case State::Ours:   cur_block.ours_lines.push_back(line); break;
                    case State::Base:   cur_block.base_lines.push_back(line); break;
                    case State::Theirs: cur_block.theirs_lines.push_back(line); break;
                }
            }
        }
        flush_plain();
        return doc;
    }

    // Writes the resolved file back to disk cleanly (only when all blocks are resolved)
    bool write_resolved(const std::string& full_path) const {
        if (!all_resolved()) return false;
        std::ofstream ofs(full_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;

        for (const auto& seg : segments) {
            if (!seg.is_conflict) {
                for (const auto& l : seg.plain_lines) ofs << l << '\n';
            } else {
                const auto& b = blocks[static_cast<size_t>(seg.block_index)];
                if (b.choice == ConflictChoice::Ours || b.choice == ConflictChoice::Both) {
                    for (const auto& l : b.ours_lines) ofs << l << '\n';
                }
                if (b.choice == ConflictChoice::Theirs || b.choice == ConflictChoice::Both) {
                    for (const auto& l : b.theirs_lines) ofs << l << '\n';
                }
            }
        }
        return ofs.good();
    }
};

} // namespace git

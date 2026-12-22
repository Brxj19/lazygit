#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace git {

enum class RebaseAction : uint8_t {
    Pick,
    Squash,
    Fixup,
    Drop,
};

inline const char* rebase_action_cmd(RebaseAction a) {
    switch (a) {
        case RebaseAction::Pick:   return "pick";
        case RebaseAction::Squash: return "squash";
        case RebaseAction::Fixup:  return "fixup";
        case RebaseAction::Drop:   return "drop";
    }
    return "pick";
}

inline RebaseAction next_rebase_action(RebaseAction a) {
    switch (a) {
        case RebaseAction::Pick:   return RebaseAction::Squash;
        case RebaseAction::Squash: return RebaseAction::Fixup;
        case RebaseAction::Fixup:  return RebaseAction::Drop;
        case RebaseAction::Drop:   return RebaseAction::Pick;
    }
    return RebaseAction::Pick;
}

struct RebaseEntry {
    std::string hash;
    std::string subject;
    RebaseAction action = RebaseAction::Pick;
    std::string full_hash = {};
};

struct RebasePreviewCommit {
    std::string label;
    int squashed_count = 0; // Number of commits folded into this one
    bool modified = false;
};

struct RebasePlan {
    std::string onto_base; // Parent hash of oldest commit, or "--root"
    bool onto_root = false;
    std::string head; // HEAD when the plan was made; the plan is only valid for that commit
    std::vector<RebaseEntry> entries; // Oldest -> Newest (execution order)

    // Computes a live preview of the resulting linear commit stack before execution!
    std::vector<RebasePreviewCommit> preview() const {
        std::vector<RebasePreviewCommit> out;
        for (const auto& e : entries) {
            if (e.action == RebaseAction::Drop) continue;
            if ((e.action == RebaseAction::Squash || e.action == RebaseAction::Fixup) && !out.empty()) {
                out.back().squashed_count++;
                out.back().modified = true;
                if (e.action == RebaseAction::Squash) {
                    out.back().label += " + " + e.subject;
                }
            } else {
                out.push_back({e.subject, 0, false});
            }
        }
        // Display newest-on-top like git log
        std::reverse(out.begin(), out.end());
        return out;
    }

    // Why this plan cannot run, or an empty string when it can
    std::string problem() const {
        if (entries.empty()) return "Rebase plan is empty";
        for (const auto& e : entries) {
            if (e.action == RebaseAction::Drop) continue;
            if (e.action != RebaseAction::Pick) return "First kept commit cannot be squash or fixup";
            return "";
        }
        return onto_root ? "Cannot drop every commit in the repository" : "";
    }

    std::string todo() const {
        std::string out;
        for (const auto& e : entries) {
            out += std::string(rebase_action_cmd(e.action)) + ' ' +
                   (e.full_hash.empty() ? e.hash : e.full_hash) + ' ' + e.subject + '\n';
        }
        return out;
    }
};

} // namespace git

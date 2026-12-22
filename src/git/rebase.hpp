#pragma once

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <utility>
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
};

struct RebasePreviewCommit {
    std::string label;
    int squashed_count = 0; // Number of commits folded into this one
    bool modified = false;
};

struct RebasePlan {
    std::string onto_base; // Parent hash of oldest commit, or "--root"
    bool onto_root = false;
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

    // Executes the interactive rebase natively using a temporary GIT_SEQUENCE_EDITOR script
    // and non-interactive GIT_EDITOR=true (so squash commits automatically keep combined messages).
    static std::pair<bool, std::string> execute(const std::string& root, const RebasePlan& plan) {
        if (plan.entries.empty()) return {false, "Rebase plan is empty"};

        // First non-dropped commit cannot be squash/fixup
        for (const auto& e : plan.entries) {
            if (e.action == RebaseAction::Drop) continue;
            if (e.action == RebaseAction::Squash || e.action == RebaseAction::Fixup) {
                return {false, "First kept commit cannot be squash or fixup"};
            }
            break;
        }

        const std::string pid = std::to_string(::getpid());
        const std::string todo_path = "/tmp/gitforge_rebase_todo_" + pid + ".txt";
        const std::string ed_path   = "/tmp/gitforge_rebase_ed_" + pid + ".sh";

        {
            std::ofstream tf(todo_path, std::ios::trunc);
            if (!tf) return {false, "Failed to write rebase todo file"};
            for (const auto& e : plan.entries) {
                tf << rebase_action_cmd(e.action) << ' ' << e.hash << ' ' << e.subject << '\n';
            }
        }
        {
            std::ofstream ef(ed_path, std::ios::trunc);
            if (!ef) return {false, "Failed to write sequence editor helper"};
            ef << "#!/bin/sh\ncp '" << todo_path << "' \"$1\"\n";
        }
        std::filesystem::permissions(
            ed_path,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                std::filesystem::perms::owner_exec,
            std::filesystem::perm_options::replace
        );

        auto sq = [](const std::string& s) {
            std::string o = "'";
            for (char c : s) {
                if (c == '\'') o += "'\\''";
                else o += c;
            }
            o += "'";
            return o;
        };

        std::string target = plan.onto_root ? "--root" : sq(plan.onto_base);
        std::string cmd = "GIT_SEQUENCE_EDITOR=" + sq(ed_path) +
                          " GIT_EDITOR=true git -C " + sq(root) +
                          " rebase -i " + target + " 2>&1";

        FILE* pipe = ::popen(cmd.c_str(), "r");
        std::string out;
        if (pipe) {
            char buf[2048];
            while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) out.append(buf, n);
        }
        int status = pipe ? ::pclose(pipe) : -1;

        std::error_code ec;
        std::filesystem::remove(todo_path, ec);
        std::filesystem::remove(ed_path, ec);

        if (status == 0) {
            return {true, "Interactive rebase completed"};
        }
        // Extract first meaningful error line
        auto nl = out.find('\n');
        std::string msg = (nl == std::string::npos) ? out : out.substr(0, nl);
        if (msg.empty()) msg = "Rebase stopped (check for conflicts)";
        return {false, msg};
    }
};

} // namespace git

#pragma once

#include "diff/highlighter.hpp"
#include "git/conflict.hpp"
#include "git/rebase.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace git {

struct DiffLine {
    enum class Kind { Context, Add, Del, HunkHeader };
    Kind kind = Kind::Context;
    int old_line = 0;
    int new_line = 0;
    int hunk_index = -1;
    int raw_in_hunk = -1; // Index inside Hunk::raw_lines for exact single-line patching
    std::string text;
    diff::ByteRange word_hl{};
};

struct Hunk {
    std::string header;
    int old_start = 1;
    int new_start = 1;
    int added = 0;
    int removed = 0;
    bool staged = false;
    std::vector<std::string> raw_lines;
};

struct FileChange {
    std::string path;
    char status = 'M'; // M, A, D, ?, ! (conflict)
    int additions = 0;
    int deletions = 0;
    bool staged = false;
    bool has_staged = false;
    bool has_unstaged = false;
    bool is_conflicted = false;
    ConflictDocument conflict;
    std::vector<Hunk> hunks;
    std::vector<DiffLine> lines;
};

struct BranchInfo {
    std::string name;
    std::string upstream;
    bool is_current = false;
};

struct CommitInfo {
    std::string hash;
    std::string author;
    std::string when;
    std::string subject;
    std::string refs;
    int lane = 0;
    bool is_merge = false;
    std::vector<std::string> summary_lines;
};

struct CommitDiff {
    std::string hash;
    std::string stat_summary;
    std::vector<DiffLine> lines;
};

struct OpResult {
    bool ok = false;
    std::string message;
};

struct RepoSnapshot {
    std::string repo_name;
    std::string repo_path;
    std::string branch = "main";
    int ahead = 0;
    int behind = 0;
    bool is_live_git = false;
    bool in_merge = false;
    bool in_rebase = false;
    std::vector<FileChange> files;
    std::vector<CommitInfo> commits;
    std::vector<BranchInfo> branches;
};

class RepoLoader {
public:
    static RepoSnapshot load(const std::string& target_dir) {
        std::string root = trim(run_git(target_dir, "rev-parse --show-toplevel"));
        if (!root.empty()) {
            return load_live_repo(root);
        }
        return make_demo_repo();
    }

    static CommitDiff load_commit_diff(const std::string& root, const std::string& hash) {
        CommitDiff cd{};
        cd.hash = hash;
        if (root.empty()) return cd;

        cd.stat_summary = trim(run_git(root, "show --stat --format= " + shell_quote(hash)));
        std::string patch = run_git(root, "show --patch --format= " + shell_quote(hash));
        FileChange dummy{};
        parse_unified_diff(patch, dummy, false);
        cd.lines = std::move(dummy.lines);
        if (cd.lines.size() > 600) cd.lines.resize(600);
        return cd;
    }

    // ─────────────────── Real Git Write Operations ───────────────────

    static OpResult stage_file(const std::string& root, const std::string& path) {
        auto [code, out] = run_git_status(root, "add -- " + shell_quote(path));
        if (code == 0) return {true, "Staged " + path};
        return {false, "Stage failed: " + first_line(out)};
    }

    static OpResult unstage_file(const std::string& root, const std::string& path) {
        auto [code, out] = run_git_status(root, "restore --staged -- " + shell_quote(path));
        if (code != 0) {
            auto [c2, o2] = run_git_status(root, "rm --cached -q -- " + shell_quote(path));
            if (c2 == 0) return {true, "Unstaged " + path};
            return {false, "Unstage failed: " + first_line(o2.empty() ? out : o2)};
        }
        return {true, "Unstaged " + path};
    }

    static OpResult stage_hunk(const std::string& root, const FileChange& file,
                               int hunk_idx, bool unstage) {
        if (hunk_idx < 0 || hunk_idx >= static_cast<int>(file.hunks.size())) {
            return {false, "Invalid hunk index"};
        }
        const auto& h = file.hunks[static_cast<size_t>(hunk_idx)];
        if (h.raw_lines.empty()) {
            return unstage ? unstage_file(root, file.path) : stage_file(root, file.path);
        }

        std::string patch;
        patch += "--- a/" + file.path + "\n";
        patch += "+++ b/" + file.path + "\n";
        patch += h.header + "\n";
        for (const auto& rl : h.raw_lines) patch += rl + "\n";

        std::string args = unstage
            ? "apply --cached --reverse --unidiff-zero --whitespace=nowarn -"
            : "apply --cached --unidiff-zero --whitespace=nowarn -";
        auto [code, out] = run_git_with_stdin(root, args, patch);
        if (code == 0) {
            return {true, (unstage ? "Unstaged hunk #" : "Staged hunk #") + std::to_string(hunk_idx + 1)};
        }
        return {false, "Hunk apply failed: " + first_line(out)};
    }

    // Exact single-line staging & unstaging: builds a minimal valid unified patch
    // containing only the targeted '+' or '-' line with recomputed hunk line counts.
    static OpResult stage_line(const std::string& root, const FileChange& file, int diff_line_idx) {
        if (diff_line_idx < 0 || diff_line_idx >= static_cast<int>(file.lines.size())) {
            return {false, "Invalid diff line"};
        }
        const auto& dl = file.lines[static_cast<size_t>(diff_line_idx)];
        if (dl.kind != DiffLine::Kind::Add && dl.kind != DiffLine::Kind::Del) {
            return {false, "Select an added (+) or removed (-) line to stage"};
        }
        if (dl.hunk_index < 0 || dl.hunk_index >= static_cast<int>(file.hunks.size())) {
            return {false, "Line is not in a patchable hunk"};
        }
        const auto& h = file.hunks[static_cast<size_t>(dl.hunk_index)];
        if (dl.raw_in_hunk < 0 || dl.raw_in_hunk >= static_cast<int>(h.raw_lines.size())) {
            return stage_file(root, file.path);
        }

        const bool unstage = h.staged;
        std::vector<std::string> body;
        int old_cnt = 0;
        int new_cnt = 0;

        for (int i = 0; i < static_cast<int>(h.raw_lines.size()); ++i) {
            const std::string& rl = h.raw_lines[static_cast<size_t>(i)];
            if (rl.empty()) continue;
            char prefix = rl[0];

            if (prefix == ' ') {
                body.push_back(rl);
                ++old_cnt;
                ++new_cnt;
            } else if (i == dl.raw_in_hunk) {
                body.push_back(rl);
                if (prefix == '+') ++new_cnt;
                else if (prefix == '-') ++old_cnt;
            } else if (!unstage) {
                // Forward staging: Index matches old side (' ' and '-'), omit unselected '+'
                if (prefix == '-') {
                    body.push_back(" " + rl.substr(1));
                    ++old_cnt;
                    ++new_cnt;
                }
            } else {
                // Reverse unstaging: Index matches new side (' ' and '+'), omit unselected '-'
                if (prefix == '+') {
                    body.push_back(" " + rl.substr(1));
                    ++old_cnt;
                    ++new_cnt;
                }
            }
        }

        char hdr[96];
        std::snprintf(hdr, sizeof(hdr), "@@ -%d,%d +%d,%d @@",
                      h.old_start, old_cnt, h.new_start, new_cnt);

        std::string patch;
        patch += "--- a/" + file.path + "\n";
        patch += "+++ b/" + file.path + "\n";
        patch += std::string(hdr) + "\n";
        for (const auto& l : body) patch += l + "\n";

        std::string args = unstage
            ? "apply --cached --reverse --unidiff-zero --whitespace=nowarn -"
            : "apply --cached --unidiff-zero --whitespace=nowarn -";
        auto [code, out] = run_git_with_stdin(root, args, patch);
        if (code == 0) {
            return {true, unstage ? "Unstaged 1 line" : "Staged 1 line"};
        }
        return {false, "Line patch failed: " + first_line(out)};
    }

    static OpResult resolve_conflict_file(const std::string& root, const ConflictDocument& doc) {
        std::string full_path = root + "/" + doc.path;
        if (!doc.write_resolved(full_path)) {
            return {false, "Resolve all conflict blocks before marking resolved"};
        }
        auto [code, out] = run_git_status(root, "add -- " + shell_quote(doc.path));
        if (code == 0) return {true, "Resolved & staged " + doc.path};
        return {false, "Failed to stage resolved file: " + first_line(out)};
    }

    static OpResult commit(const std::string& root, const std::string& subject,
                           const std::string& body) {
        if (trim(subject).empty()) return {false, "Commit message cannot be empty"};
        std::string args = "commit -m " + shell_quote(subject);
        if (!trim(body).empty()) args += " -m " + shell_quote(body);
        auto [code, out] = run_git_status(root, args);
        if (code == 0) return {true, "Committed: " + subject};
        return {false, first_line(out).empty() ? "Nothing staged to commit" : first_line(out)};
    }

    static OpResult checkout_branch(const std::string& root, const std::string& branch) {
        auto [code, out] = run_git_status(root, "checkout " + shell_quote(branch));
        if (code == 0) return {true, "Switched to " + branch};
        return {false, "Checkout failed: " + first_line(out)};
    }

    static std::pair<OpResult, std::string> discard_file_safe(const std::string& root,
                                                              const std::string& path,
                                                              char status) {
        std::string snap_sha = trim(run_git(root, "stash create"));
        if (status == '?') {
            std::error_code ec;
            std::filesystem::remove(root + "/" + path, ec);
            if (!ec) return {{true, "Removed untracked " + path}, snap_sha};
            return {{false, "Could not remove " + path}, ""};
        }
        auto [code, out] = run_git_status(root, "checkout -- " + shell_quote(path));
        if (code == 0) {
            return {{true, "Discarded " + path + (snap_sha.empty() ? "" : " (press u to undo)")}, snap_sha};
        }
        return {{false, "Discard failed: " + first_line(out)}, ""};
    }

    static OpResult apply_undo_snapshot(const std::string& root, const std::string& sha) {
        if (sha.empty()) return {false, "Nothing to undo"};
        auto [code, out] = run_git_status(root, "stash apply --quiet " + shell_quote(sha));
        if (code == 0) return {true, "Restored discarded changes"};
        return {false, "Undo failed: " + first_line(out)};
    }

    // Builds an interactive rebase plan for the most recent linear commits (up to max_n)
    static RebasePlan build_rebase_plan(const std::string& root, int max_n = 8) {
        RebasePlan plan{};
        std::string log_out = run_git(
            root,
            "log -n " + std::to_string(max_n) + " --format=%h%x1f%s%x1f%P"
        );
        std::istringstream iss(log_out);
        std::string row;
        std::string oldest_parent;

        while (std::getline(iss, row)) {
            std::vector<std::string> p;
            std::istringstream ps(row);
            std::string f;
            while (std::getline(ps, f, '\x1f')) p.push_back(f);
            if (p.size() < 2) continue;

            std::string parents = (p.size() >= 3) ? trim(p[2]) : "";
            // Stop before merge commits so rebase stays clean & linear
            if (parents.find(' ') != std::string::npos) break;

            plan.entries.push_back({p[0], p[1], RebaseAction::Pick});
            oldest_parent = parents;
            if (parents.empty()) break; // Reached root commit
        }

        // Git rebase todo order is oldest -> newest
        std::reverse(plan.entries.begin(), plan.entries.end());
        if (oldest_parent.empty()) {
            plan.onto_root = true;
        } else {
            plan.onto_root = false;
            plan.onto_base = oldest_parent;
        }
        return plan;
    }

    // Runs Push / Pull / Fetch with live \r/\n progress streaming!
    static OpResult run_remote_streaming(const std::string& root,
                                         const std::string& args,
                                         const std::string& op_name,
                                         const std::function<void(const std::string&)>& on_progress) {
        std::string cmd = "git -C " + shell_quote(root) + " " + args + " 2>&1";
        FILE* pipe = ::popen(cmd.c_str(), "r");
        if (!pipe) return {false, op_name + " failed: could not spawn git"};

        std::string last_line;
        std::string current;
        int ch = 0;
        while ((ch = std::fgetc(pipe)) != EOF) {
            if (ch == '\r' || ch == '\n') {
                std::string cleaned = trim(current);
                if (!cleaned.empty()) {
                    last_line = cleaned;
                    if (on_progress) on_progress(cleaned);
                }
                current.clear();
            } else {
                current.push_back(static_cast<char>(ch));
            }
        }
        if (!trim(current).empty()) {
            last_line = trim(current);
            if (on_progress) on_progress(last_line);
        }

        int status = ::pclose(pipe);
        if (status == 0) {
            return {true, op_name + " complete" + (last_line.empty() ? "" : ": " + last_line)};
        }
        return {false, op_name + " failed: " + (last_line.empty() ? "check remote/upstream" : last_line)};
    }

private:
    static std::string shell_quote(const std::string& s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "'\\''";
            else out += c;
        }
        out += "'";
        return out;
    }

    static std::string run_git(const std::string& dir, const std::string& args) {
        std::string cmd = "git -C " + shell_quote(dir) + " " + args + " 2>/dev/null";
        FILE* pipe = ::popen(cmd.c_str(), "r");
        if (!pipe) return {};
        std::string result;
        char buf[4096];
        while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) result.append(buf, n);
        ::pclose(pipe);
        return result;
    }

    static std::pair<int, std::string> run_git_status(const std::string& dir, const std::string& args) {
        std::string cmd = "git -C " + shell_quote(dir) + " " + args + " 2>&1";
        FILE* pipe = ::popen(cmd.c_str(), "r");
        if (!pipe) return {-1, "Failed to spawn git"};
        std::string result;
        char buf[4096];
        while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) result.append(buf, n);
        int status = ::pclose(pipe);
        return {status, result};
    }

    static std::pair<int, std::string> run_git_with_stdin(const std::string& dir,
                                                          const std::string& args,
                                                          const std::string& input) {
        std::string tmp = "/tmp/gitforge_patch_" + std::to_string(::getpid()) + ".diff";
        if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
            std::fwrite(input.data(), 1, input.size(), f);
            std::fclose(f);
        }
        auto res = run_git_status(dir, args + " < " + shell_quote(tmp));
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return res;
    }

    static std::string trim(std::string s) {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        return s.substr(i);
    }

    static std::string first_line(const std::string& s) {
        auto pos = s.find('\n');
        return trim(pos == std::string::npos ? s : s.substr(0, pos));
    }

    static void compute_line_pair_highlights(std::vector<DiffLine>& lines, size_t start_idx) {
        size_t i = start_idx;
        while (i < lines.size()) {
            if (lines[i].kind != DiffLine::Kind::Del) { ++i; continue; }
            size_t del_start = i;
            while (i < lines.size() && lines[i].kind == DiffLine::Kind::Del) ++i;
            size_t del_end = i;
            size_t add_start = i;
            while (i < lines.size() && lines[i].kind == DiffLine::Kind::Add) ++i;
            size_t add_end = i;

            size_t pairs = std::min(del_end - del_start, add_end - add_start);
            for (size_t p = 0; p < pairs; ++p) {
                auto [dr, ar] = diff::compute_word_diff(
                    lines[del_start + p].text, lines[add_start + p].text);
                lines[del_start + p].word_hl = dr;
                lines[add_start + p].word_hl = ar;
            }
        }
    }

    static void parse_unified_diff(const std::string& raw, FileChange& fc, bool mark_staged) {
        size_t initial_lines = fc.lines.size();
        std::istringstream iss(raw);
        std::string line;
        int old_ln = 0, new_ln = 0;
        int cur_hunk = -1;

        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("diff --git ", 0) == 0 || line.rfind("index ", 0) == 0 ||
                line.rfind("--- ", 0) == 0 || line.rfind("+++ ", 0) == 0) {
                cur_hunk = -1;
                continue;
            }
            if (line.rfind("@@", 0) == 0) {
                cur_hunk = static_cast<int>(fc.hunks.size());
                int o = 1, n = 1;
                if (std::sscanf(line.c_str(), "@@ -%d", &o) == 1) old_ln = o;
                if (auto pos = line.find('+'); pos != std::string::npos) {
                    if (std::sscanf(line.c_str() + pos, "+%d", &n) == 1) new_ln = n;
                }
                Hunk h{};
                h.header = line;
                h.old_start = o;
                h.new_start = n;
                h.staged = mark_staged;
                fc.hunks.push_back(h);
                fc.lines.push_back({DiffLine::Kind::HunkHeader, 0, 0, cur_hunk, -1, line, {}});
            } else if (cur_hunk >= 0) {
                auto& hk = fc.hunks[static_cast<size_t>(cur_hunk)];
                int raw_idx = static_cast<int>(hk.raw_lines.size());
                if (!line.empty() && line[0] == '+') {
                    fc.lines.push_back({DiffLine::Kind::Add, 0, new_ln++, cur_hunk, raw_idx, line.substr(1), {}});
                    hk.raw_lines.push_back(line);
                    fc.additions++;
                    hk.added++;
                } else if (!line.empty() && line[0] == '-') {
                    fc.lines.push_back({DiffLine::Kind::Del, old_ln++, 0, cur_hunk, raw_idx, line.substr(1), {}});
                    hk.raw_lines.push_back(line);
                    fc.deletions++;
                    hk.removed++;
                } else if (!line.empty() && line[0] == ' ') {
                    fc.lines.push_back({DiffLine::Kind::Context, old_ln++, new_ln++, cur_hunk, raw_idx, line.substr(1), {}});
                    hk.raw_lines.push_back(line);
                } else if (line.rfind("\\ No newline", 0) == 0) {
                    hk.raw_lines.push_back(line);
                }
            }
        }

        compute_line_pair_highlights(fc.lines, initial_lines);
    }

    static void parse_multi_file_diff(const std::string& raw,
                                      std::vector<FileChange>& files,
                                      bool mark_staged) {
        if (raw.empty()) return;
        std::istringstream iss(raw);
        std::string line;
        std::string current_path;
        std::string current_chunk;

        auto flush = [&]() {
            if (current_path.empty() || current_chunk.empty()) return;
            for (auto& fc : files) {
                if (fc.path == current_path && !fc.is_conflicted) {
                    parse_unified_diff(current_chunk, fc, mark_staged);
                    break;
                }
            }
        };

        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("diff --git ", 0) == 0) {
                flush();
                current_path.clear();
                current_chunk.clear();
                if (auto pos = line.find(" b/"); pos != std::string::npos) {
                    current_path = line.substr(pos + 3);
                }
            } else if (!current_path.empty()) {
                current_chunk += line;
                current_chunk += '\n';
            }
        }
        flush();
    }

    static RepoSnapshot load_live_repo(const std::string& root) {
        RepoSnapshot snap{};
        snap.is_live_git = true;
        snap.repo_path = root;
        snap.repo_name = std::filesystem::path(root).filename().string();

        // Detect active merge / rebase state
        snap.in_merge = std::filesystem::exists(root + "/.git/MERGE_HEAD");
        snap.in_rebase = std::filesystem::exists(root + "/.git/rebase-merge") ||
                         std::filesystem::exists(root + "/.git/rebase-apply");

        // 1. Single status call gets branch, ahead/behind, unmerged conflicts, tracked & untracked files
        std::string status_out = run_git(root, "status --porcelain=v2 --branch -uall");
        bool any_staged = false;
        bool any_unstaged = false;
        {
            std::istringstream ss(status_out);
            std::string row;
            while (std::getline(ss, row)) {
                if (row.empty()) continue;
                if (row.rfind("# branch.head ", 0) == 0) {
                    snap.branch = row.substr(14);
                } else if (row.rfind("# branch.ab ", 0) == 0) {
                    int a = 0, b = 0;
                    if (std::sscanf(row.c_str() + 12, "+%d -%d", &a, &b) == 2) {
                        snap.ahead = a;
                        snap.behind = b;
                    }
                } else if (row[0] == 'u') {
                    // Porcelain v2 unmerged entry: "u XY sub m1 m2 m3 mW h1 h2 h3 <path>" (10 spaces)
                    int spaces = 0;
                    size_t pos = 0;
                    while (pos < row.size() && spaces < 10) {
                        if (row[pos] == ' ') ++spaces;
                        ++pos;
                    }
                    if (pos >= row.size()) continue;
                    std::string path = row.substr(pos);

                    FileChange fc{};
                    fc.path = path;
                    fc.status = '!';
                    fc.is_conflicted = true;
                    fc.has_unstaged = true;
                    fc.conflict = ConflictDocument::parse_file(root + "/" + path, path);
                    snap.files.push_back(std::move(fc));
                } else if (row[0] == '1' || row[0] == '2') {
                    if (row.size() < 5) continue;
                    char x = row[2], y = row[3];
                    int spaces = 0;
                    size_t pos = 0;
                    int target_spaces = (row[0] == '1') ? 8 : 9;
                    while (pos < row.size() && spaces < target_spaces) {
                        if (row[pos] == ' ') ++spaces;
                        ++pos;
                    }
                    if (pos >= row.size()) continue;
                    std::string path = row.substr(pos);
                    if (row[0] == '2') {
                        if (auto tab = path.find('\t'); tab != std::string::npos) path = path.substr(0, tab);
                    }

                    FileChange fc{};
                    fc.path = path;
                    fc.has_staged = (x != '.');
                    fc.has_unstaged = (y != '.');
                    fc.staged = fc.has_staged && !fc.has_unstaged;
                    fc.status = (y != '.') ? y : x;
                    if (fc.has_staged) any_staged = true;
                    if (fc.has_unstaged) any_unstaged = true;
                    snap.files.push_back(std::move(fc));
                } else if (row[0] == '?' && row.size() > 2) {
                    std::string path = row.substr(2);
                    FileChange fc{};
                    fc.path = path;
                    fc.status = '?';
                    fc.has_unstaged = true;
                    if (FILE* f = std::fopen((root + "/" + path).c_str(), "r")) {
                        Hunk h{"@@ -0,0 +1 @@ (new untracked file)", 0, 1, 0, 0, false, {}};
                        fc.hunks.push_back(h);
                        fc.lines.push_back({DiffLine::Kind::HunkHeader, 0, 0, 0, -1, h.header, {}});
                        char lbuf[1024];
                        int ln = 1;
                        while (ln <= 150 && std::fgets(lbuf, sizeof(lbuf), f)) {
                            std::string s(lbuf);
                            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                            fc.lines.push_back({DiffLine::Kind::Add, 0, ln++, 0, -1, s, {}});
                            fc.additions++;
                            fc.hunks[0].added++;
                        }
                        std::fclose(f);
                    }
                    snap.files.push_back(std::move(fc));
                }
                if (snap.files.size() >= 80) break;
            }
        }
        if (snap.branch.empty()) snap.branch = "HEAD";

        // 2 & 3. Batch ALL staged diffs in 1 call, and ALL unstaged diffs in 1 call
        if (any_staged) {
            parse_multi_file_diff(run_git(root, "diff --cached --no-color"), snap.files, true);
        }
        if (any_unstaged) {
            parse_multi_file_diff(run_git(root, "diff --no-color"), snap.files, false);
        }

        // 4. Local branches
        std::string br_out = run_git(
            root,
            "for-each-ref --sort=-committerdate refs/heads --format='%(HEAD)%09%(refname:short)%09%(upstream:short)'"
        );
        {
            std::istringstream bs(br_out);
            std::string brow;
            while (std::getline(bs, brow)) {
                std::vector<std::string> p;
                std::istringstream ps(brow);
                std::string f;
                while (std::getline(ps, f, '\t')) p.push_back(f);
                if (p.size() < 2) continue;
                BranchInfo bi{};
                bi.is_current = (p[0] == "*");
                bi.name = p[1];
                if (p.size() >= 3) bi.upstream = p[2];
                snap.branches.push_back(std::move(bi));
            }
        }

        // 5. Recent commit history
        std::string log_out = run_git(
            root,
            "log -n 40 --format=%h%x1f%an%x1f%ar%x1f%s%x1f%D%x1f%P"
        );
        {
            std::istringstream ls(log_out);
            std::string row;
            while (std::getline(ls, row)) {
                std::vector<std::string> parts;
                std::istringstream ps(row);
                std::string field;
                while (std::getline(ps, field, '\x1f')) parts.push_back(field);
                if (parts.size() < 4) continue;

                CommitInfo ci{};
                ci.hash = parts[0];
                ci.author = parts[1];
                ci.when = parts[2];
                ci.subject = parts[3];
                if (parts.size() >= 5) ci.refs = parts[4];
                if (parts.size() >= 6) ci.is_merge = (parts[5].find(' ') != std::string::npos);
                ci.lane = ci.is_merge ? 1 : 0;
                snap.commits.push_back(std::move(ci));
            }
        }

        return snap;
    }

    static RepoSnapshot make_demo_repo() {
        RepoSnapshot snap{};
        snap.repo_name = "gitforge-demo";
        snap.branch = "feat/sync-renderer";
        snap.ahead = 3;
        snap.behind = 1;
        snap.is_live_git = false;

        snap.branches = {
            {"feat/sync-renderer", "origin/feat/sync-renderer", true},
            {"main", "origin/main", false},
            {"perf/kqueue-watcher", "", false},
            {"fix/word-diff-highlights", "", false},
        };

        {
            FileChange f{};
            f.path = "src/term/renderer.hpp";
            f.status = 'M';
            f.has_unstaged = true;
            std::string raw =
                "@@ -18,10 +18,15 @@ class Renderer {\n"
                "     void present(const Canvas& back) {\n"
                "         const int w = back.width();\n"
                "         const int h = back.height();\n"
                "-        out_.clear();\n"
                "+        out_.clear();\n"
                "+        // DEC 2026: Synchronized Output eliminates frame flicker\n"
                "+        out_ += \"\\x1b[?2026h\";\n"
                " \n"
                "         for (int y = 0; y < h; ++y) {\n"
                "             for (int x = 0; x < w; ++x) {\n"
                "-                emit_cell(x, y, back.at(x, y));\n"
                "+                const Cell& next = back.at(x, y);\n"
                "+                if (!force_full_ && next == front_.at(x, y)) continue;\n"
                "+                front_.at(x, y) = next;\n"
                "+                emit_diff_cell(x, y, next);\n"
                "             }\n"
                "         }\n"
                "+        out_ += \"\\x1b[?2026l\";\n"
                "     }\n";
            parse_unified_diff(raw, f, false);
            snap.files.push_back(std::move(f));
        }

        // Demo conflicted file so users can test the 3-way resolver right away!
        {
            FileChange f{};
            f.path = "src/config/defaults.hpp";
            f.status = '!';
            f.is_conflicted = true;
            f.has_unstaged = true;
            f.conflict.path = f.path;
            f.conflict.segments.push_back({false, {"namespace config {", "constexpr int kDefaultSidebarWidth = 30;"}, -1});
            f.conflict.blocks.push_back({
                "HEAD (feat/sync-renderer)",
                "origin/main",
                {"constexpr int kTargetFps = 120;", "constexpr bool kEnableSyncOutput = true;"},
                {"constexpr int kTargetFps = 60;"},
                {"constexpr int kTargetFps = 60;", "constexpr bool kEnableKittyGraphics = true;"},
                ConflictChoice::Unresolved
            });
            f.conflict.segments.push_back({true, {}, 0});
            f.conflict.segments.push_back({false, {"} // namespace config"}, -1});
            snap.files.push_back(std::move(f));
        }

        snap.commits = {
            {"a84f2c1", "You", "4 minutes ago", "feat(term): add DEC 2026 synchronized frame output", "HEAD -> feat/sync-renderer", 0, false,
             {"Replaced raw stdout redraws with double-buffered cell diffing."}},
            {"7d19e0b", "You", "42 minutes ago", "feat(ui): alpha-composited scrim & floating command palette", "", 0, false,
             {"Implemented Porter-Duff RGBA source-over cell blending."}},
            {"f02b8e9", "Alex", "5 hours ago", "perf(git): cancel stale diff queries on rapid scroll", "", 1, false,
             {"Uses latest-wins background diff worker."}},
            {"9b441d2", "You", "yesterday", "feat(mouse): SGR 1003/1006 hover highlights & drag-resize", "", 0, false,
             {"Full any-event mouse tracking for hover states and split-pane resizing."}},
        };

        return snap;
    }
};

} // namespace git

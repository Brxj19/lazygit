#pragma once

#include "diff/highlighter.hpp"
#include "git/conflict.hpp"
#include "git/patch.hpp"
#include "git/process.hpp"
#include "git/rebase.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace git {

struct FileChange {
    std::string path;
    std::string old_path; // Set for renames
    char status = 'M'; // M, A, D, R, T, ?, ! (conflict)
    int additions = 0;
    int deletions = 0;
    bool staged = false;
    bool has_staged = false;
    bool has_unstaged = false;
    bool is_conflicted = false;
    bool is_submodule = false;
    bool submodule_commit_changed = false;
    bool preview_pending = false; // Untracked file whose content is not loaded yet
    ConflictDocument conflict;
    std::vector<Hunk> hunks;
    std::vector<DiffLine> lines;

    bool has_change_lines() const {
        return std::any_of(lines.begin(), lines.end(), [](const DiffLine& l) { return l.is_change(); });
    }
};

struct BranchInfo {
    std::string name;
    std::string upstream;
    bool is_current = false;
};

struct CommitInfo {
    std::string hash; // Abbreviated, for display
    std::string author;
    std::string when;
    std::string subject;
    std::string refs;
    int lane = 0;
    bool is_merge = false;
    std::vector<std::string> summary_lines;
    std::string full_hash = {};
};

struct CommitDiff {
    std::string hash;
    std::vector<DiffLine> lines;
};

struct OpResult {
    bool ok = false;
    std::string message;
};

// What is needed to bring a discarded file back
struct DiscardRecord {
    struct State {
        enum class Kind { Missing, File, Symlink, Other };
        Kind kind = Kind::Missing;
        std::string blob; // Object id of the exact bytes (or of the link target)
        std::filesystem::perms perms = std::filesystem::perms::none;
        bool same_content(const State& o) const { return kind == o.kind && blob == o.blob; }
    };
    std::string path;
    State before;
    State after;
};

enum class InProgress { None, Merge, Rebase, CherryPick, Revert, ApplyMail };

inline const char* in_progress_name(InProgress p) {
    switch (p) {
        case InProgress::Merge:      return "merge";
        case InProgress::Rebase:     return "rebase";
        case InProgress::CherryPick: return "cherry-pick";
        case InProgress::Revert:     return "revert";
        case InProgress::ApplyMail:  return "am";
        case InProgress::None:       break;
    }
    return "";
}

enum class RemoteOp { Push, Pull, Fetch };

struct RepoSnapshot {
    std::string error; // Non-empty when the repository could not be read
    std::string repo_name;
    std::string repo_path;
    std::string git_dir;
    std::string common_dir;
    std::string branch = "main";
    bool detached = false;
    int ahead = 0;
    int behind = 0;
    bool is_live_git = false;
    InProgress in_progress = InProgress::None;
    std::vector<FileChange> files;
    std::vector<CommitInfo> commits;
    std::vector<BranchInfo> branches;
};

class RepoLoader {
public:
    static constexpr int kHistoryLimit = 300;
    static constexpr size_t kPreviewBytes = 256 * 1024;
    static constexpr size_t kMaxPatchLines = 20000;

    static RepoSnapshot load(const std::string& dir, CancelToken* cancel = nullptr) {
        RepoSnapshot snap{};
        auto r = Process::run({"git", "-C", dir, "rev-parse", "--show-toplevel"}, with(cancel));
        std::string root = chomp(r.out);
        if (!r.ok() || root.empty()) {
            snap.error = r.err.empty() ? "Not a Git working tree: " + dir : summarize_error(r.err);
            return snap;
        }
        load_live_repo(root, snap, cancel);
        return snap;
    }

    static CommitDiff load_commit_diff(const std::string& root, const std::string& hash,
                                       CancelToken* cancel = nullptr) {
        CommitDiff cd{};
        cd.hash = hash;
        // Merge commits are shown against their first parent
        std::vector<std::string> args = {"show", "-m", "--first-parent", "--format="};
        append(args, diff_flags());
        args.push_back(hash);
        args.push_back("--");
        auto files = parse_patch(read(root, args, cancel).out, false);
        for (auto& f : files) {
            cd.lines.push_back({DiffLine::Kind::FileHeader, 0, 0, -1, -1,
                f.path + "  +" + std::to_string(f.additions) + " -" + std::to_string(f.deletions), {}, {}});
            for (auto& l : f.lines) cd.lines.push_back(std::move(l));
            if (cd.lines.size() > kMaxPatchLines) {
                cd.lines.resize(kMaxPatchLines);
                cd.lines.push_back({DiffLine::Kind::Info, 0, 0, -1, -1, "Patch too long: the rest is not shown", {}, {}});
                break;
            }
        }
        if (cd.lines.empty())
            cd.lines.push_back({DiffLine::Kind::Info, 0, 0, -1, -1, "No file changes in this commit", {}, {}});
        return cd;
    }

    // Untracked files are read only when they are looked at
    static void load_untracked_preview(const std::string& root, FileChange& fc) {
        using Kind = DiffLine::Kind;
        fc.preview_pending = false;
        fc.hunks.clear();
        fc.lines.clear();
        fc.additions = 0;
        auto info = [&](const char* t) { fc.lines.push_back({Kind::Info, 0, 0, -1, -1, t, {}, {}}); };

        std::string full = root + "/" + fc.path, content;
        std::error_code ec;
        auto st = std::filesystem::symlink_status(full, ec);
        if (std::filesystem::is_directory(st)) { info("Nested Git repository"); return; }
        if (std::filesystem::is_symlink(st)) { info("Symbolic link"); return; }
        std::ifstream ifs(full, std::ios::binary);
        if (!ifs) { info("File cannot be read"); return; }
        content.resize(kPreviewBytes + 1);
        ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
        content.resize(static_cast<size_t>(std::max<std::streamsize>(0, ifs.gcount())));
        bool cut = content.size() > kPreviewBytes;
        if (content.find('\0') != std::string::npos) { info("Binary file: no text diff"); return; }
        if (content.empty()) { info("Empty file"); return; }

        auto lang = diff::detect_language(fc.path);
        auto lines = split_lines_keep_eol(content);
        if (cut && lines.size() > 1) lines.pop_back(); // Possibly half a line
        Hunk h{};
        h.old_start = 0;
        h.new_file = true;
        h.header = "@@ new untracked file @@";
        h.added = fc.additions = static_cast<int>(lines.size());
        fc.lines.push_back({Kind::HunkHeader, 0, 0, 0, -1, h.header, {}, lang});
        for (size_t i = 0; i < lines.size(); ++i) {
            std::string t = lines[i];
            bool eol = !t.empty() && t.back() == '\n';
            if (eol) t.pop_back();
            h.raw_lines.push_back({'+', t, eol});
            if (!t.empty() && t.back() == '\r') t.pop_back();
            fc.lines.push_back({Kind::Add, 0, static_cast<int>(i) + 1, 0, static_cast<int>(i), std::move(t), {}, lang});
        }
        fc.hunks.push_back(std::move(h));
        if (cut) info("Large file: the rest is not shown");
    }

    // ─────────────────── Staging ───────────────────

    static OpResult stage_file(const std::string& root, const FileChange& f) {
        if (!f.path.empty() && f.path.back() == '/')
            return {false, "Nested Git repository: add it as a submodule instead"};
        if (f.is_submodule && !f.submodule_commit_changed)
            return {false, "Changes are inside the submodule: commit them there first"};
        std::vector<std::string> args = {"add", "-A", "--", literal(f.path)};
        if (f.status == 'R' && f.has_unstaged && !f.old_path.empty()) args.push_back(literal(f.old_path));
        return finish(write(root, args), "Staged " + f.path, "Stage failed: ");
    }

    static OpResult unstage_file(const std::string& root, const FileChange& f) {
        // Works before the first commit too; a rename has two index entries to restore
        std::vector<std::string> args = {"reset", "-q", "--", literal(f.path)};
        if (!f.old_path.empty()) args.push_back(literal(f.old_path));
        return finish(write(root, args), "Unstaged " + f.path, "Unstage failed: ");
    }

    static OpResult stage_hunk(const std::string& root, const FileChange& f, int hunk_idx) {
        if (hunk_idx < 0 || hunk_idx >= static_cast<int>(f.hunks.size())) return {false, "Invalid hunk"};
        const Hunk& h = f.hunks[static_cast<size_t>(hunk_idx)];
        // Adding or removing the file itself, not only its lines
        if (h.new_file || h.deleted_file || f.is_submodule || f.status == 'T')
            return h.staged ? unstage_file(root, f) : stage_file(root, f);
        return apply_to_index(root, f, h, [](int) { return true; },
            (h.staged ? "Unstaged hunk #" : "Staged hunk #") + std::to_string(hunk_idx + 1));
    }

    static OpResult stage_line(const std::string& root, const FileChange& f, int line_idx) {
        if (line_idx < 0 || line_idx >= static_cast<int>(f.lines.size())) return {false, "Invalid diff line"};
        const DiffLine& dl = f.lines[static_cast<size_t>(line_idx)];
        if (!dl.is_change() || dl.hunk_index < 0) return {false, "Select an added (+) or removed (-) line"};
        const Hunk& h = f.hunks[static_cast<size_t>(dl.hunk_index)];
        if (f.is_submodule || f.status == 'T')
            return {false, "This change can only be staged as a whole file"};
        const int raw = dl.raw_in_hunk;
        return apply_to_index(root, f, h, [raw](int i) { return i == raw; },
                              h.staged ? "Unstaged 1 line" : "Staged 1 line");
    }

    // ─────────────────── Conflicts ───────────────────

    static OpResult resolve_conflict_file(const std::string& root, const ConflictDocument& doc) {
        if (!doc.all_resolved()) return {false, "Resolve every conflict in the file first"};
        const std::string full = root + "/" + doc.path;

        std::string now;
        ConflictDocument::read_file(full, now);
        if (now != doc.source) return {false, doc.path + " changed on disk: review it again"};

        if (doc.whole_file()) return resolve_whole_file(root, doc);

        if (!write_file(full, doc.resolved_content())) return {false, "Could not write " + doc.path};
        return finish(write(root, {"add", "--", literal(doc.path)}), "Resolved & staged " + doc.path,
                      "Failed to stage resolved file: ");
    }

    // ─────────────────── Commit, branches ───────────────────

    static OpResult commit(const std::string& root, const std::string& subject, const std::string& body,
                           CancelToken* cancel = nullptr) {
        if (trim(subject).empty()) return {false, "Commit message cannot be empty"};
        bool merging = read(root, {"rev-parse", "-q", "--verify", "MERGE_HEAD"}).ok();
        if (!merging && read(root, {"diff", "--cached", "--quiet", "--no-ext-diff"}).code == 0)
            return {false, "Nothing staged to commit"};
        std::string msg = subject + "\n";
        if (!trim(body).empty()) msg += "\n" + body + "\n";
        auto r = write(root, {"commit", "-F", "-"}, msg, cancel);
        return finish(r, "Committed: " + subject, "Commit failed: ");
    }

    static OpResult checkout_branch(const std::string& root, const std::string& branch) {
        // The trailing "--" keeps a file of the same name from being meant
        return finish(write(root, {"checkout", branch, "--"}), "Switched to " + branch, "Checkout failed: ");
    }

    // ─────────────────── Discard & undo ───────────────────

    // Saves the file's exact content in the object database before touching it
    static std::pair<OpResult, std::optional<DiscardRecord>> discard_file(const std::string& root,
                                                                          const FileChange& f) {
        using State = DiscardRecord::State;
        if (f.is_conflicted) return {{false, "Resolve the conflict in this file first"}, {}};
        if (f.is_submodule) return {{false, "Discard changes inside the submodule itself"}, {}};
        if (!f.path.empty() && f.path.back() == '/')
            return {{false, "Nested Git repository: not discarded"}, {}};

        DiscardRecord rec{};
        rec.path = f.path;
        auto before = worktree_state(root, f.path, true);
        if (!before || before->kind == State::Kind::Other)
            return {{false, "Could not save a copy of " + f.path + ": nothing discarded"}, {}};
        rec.before = *before;

        if (f.status == '?') {
            std::error_code ec;
            std::filesystem::remove(root + "/" + f.path, ec);
            if (ec) return {{false, "Could not remove " + f.path + ": " + ec.message()}, {}};
        } else {
            auto r = write(root, {"checkout", "-q", "--", literal(f.path)});
            if (!r.ok()) return {{false, "Discard failed: " + summarize_error(r.out)}, {}};
        }
        if (auto after = worktree_state(root, f.path, false)) rec.after = *after;
        return {{true, "Discarded " + f.path + " (press u to undo)"}, rec};
    }

    static OpResult undo_discard(const std::string& root, const DiscardRecord& rec) {
        using Kind = DiscardRecord::State::Kind;
        const std::string full = root + "/" + rec.path;
        auto now = worktree_state(root, rec.path, false);
        if (!now || !now->same_content(rec.after))
            return {false, rec.path + " changed since the discard: undo would overwrite it"};

        std::error_code ec;
        if (rec.before.kind == Kind::Missing) {
            std::filesystem::remove(full, ec);
            return ec ? OpResult{false, "Undo failed: " + ec.message()}
                      : OpResult{true, "Restored deletion of " + rec.path};
        }
        auto blob = read(root, {"cat-file", "blob", rec.before.blob});
        if (!blob.ok()) return {false, "Undo failed: " + summarize_error(blob.err)};

        std::filesystem::create_directories(std::filesystem::path(full).parent_path(), ec);
        if (rec.before.kind == Kind::Symlink || now->kind == Kind::Symlink) std::filesystem::remove(full, ec);
        if (rec.before.kind == Kind::Symlink) {
            std::filesystem::create_symlink(blob.out, full, ec);
            if (ec) return {false, "Undo failed: " + ec.message()};
        } else {
            if (!write_file(full, blob.out)) return {false, "Undo failed: could not write " + rec.path};
            std::filesystem::permissions(full, rec.before.perms, ec);
        }
        return {true, "Restored " + rec.path};
    }

    // ─────────────────── Rebase and other multi-step operations ───────────────────

    // Plan for the most recent linear commits (up to max_n)
    static RebasePlan build_rebase_plan(const std::string& root, int max_n = 8) {
        RebasePlan plan{};
        auto r = read(root, {"log", "-z", "--no-show-signature", "-n", std::to_string(max_n),
                             "--format=%h%x1f%s%x1f%P%x1f%H", "HEAD", "--"});
        for (const auto& row : split(r.out, '\0')) {
            auto p = split(row, '\x1f');
            if (p.size() < 4) continue;
            if (plan.head.empty()) plan.head = p[3];
            // Stop before merge commits so the rebase stays linear
            if (p[2].find(' ') != std::string::npos) break;
            // The oldest commit of a shallow clone only looks like a root commit
            if (p[2].empty() && chomp(read(root, {"rev-parse", "--is-shallow-repository"}).out) == "true") break;
            plan.entries.push_back({p[0], p[1], RebaseAction::Pick, p[3]});
            plan.onto_base = p[2];
            if (p[2].empty()) break; // Root commit
        }
        std::reverse(plan.entries.begin(), plan.entries.end());
        plan.onto_root = plan.onto_base.empty();
        return plan;
    }

    static OpResult execute_rebase(const std::string& root, const RebasePlan& plan,
                                   CancelToken* cancel = nullptr) {
        if (auto why = plan.problem(); !why.empty()) return {false, why};
        if (auto cur = in_progress(git_dir(root)); cur != InProgress::None)
            return {false, std::string("Finish the current ") + in_progress_name(cur) + " first"};
        // A commit made after the plan was opened would silently vanish from history
        if (chomp(read(root, {"rev-parse", "HEAD"}).out) != plan.head)
            return {false, "History changed since the plan was opened: reopen it"};

        std::error_code ec;
        std::string tmp = (std::filesystem::temp_directory_path(ec) / "gitforge-todo-XXXXXX").string();
        int fd = ::mkstemp(tmp.data());
        if (fd < 0) return {false, "Could not create the rebase plan file"};
        ::close(fd);
        if (!write_file(tmp, plan.todo())) {
            std::filesystem::remove(tmp, ec);
            return {false, "Could not write the rebase plan file"};
        }

        ProcOptions opt = with(cancel);
        opt.merge_stderr = true;
        opt.env = {{"GIT_SEQUENCE_EDITOR", "cp " + shell_quote(tmp)}};
        auto r = Process::run({"git", "-c", "rebase.updateRefs=false", "-c", "rebase.rebaseMerges=false",
                               "-C", root, "rebase", "-i", "--no-autosquash",
                               plan.onto_root ? "--root" : plan.onto_base}, opt);
        std::filesystem::remove(tmp, ec);
        if (r.ok()) return {true, "Interactive rebase completed"};
        return stopped(root, r, "Rebase");
    }

    static OpResult continue_operation(const std::string& root, CancelToken* cancel = nullptr) {
        InProgress p = in_progress(git_dir(root));
        if (p == InProgress::None) return {false, "Nothing to continue"};
        if (!chomp(read(root, {"ls-files", "-u"}).out).empty())
            return {false, "Resolve all conflicts first"};
        std::vector<std::string> args = {in_progress_name(p), "--continue"};
        if (p == InProgress::Merge) args = {"commit", "--no-edit"};
        auto r = write(root, args, "", cancel);
        if (r.ok()) return {true, std::string("Finished ") + in_progress_name(p)};
        return stopped(root, r, std::string("The ") + in_progress_name(p));
    }

    static OpResult abort_operation(const std::string& root) {
        InProgress p = in_progress(git_dir(root));
        if (p == InProgress::None) return {false, "Nothing to abort"};
        return finish(write(root, {in_progress_name(p), "--abort"}),
                      std::string("Aborted ") + in_progress_name(p), "Abort failed: ");
    }

    // ─────────────────── Push / Pull / Fetch ───────────────────

    static OpResult run_remote(const std::string& root, RemoteOp op,
                               const std::function<void(const std::string&)>& on_progress,
                               CancelToken* cancel = nullptr) {
        const std::string name = op == RemoteOp::Push ? "Push" : op == RemoteOp::Pull ? "Pull" : "Fetch";
        auto remotes = split(chomp(read(root, {"remote"}).out), '\n');
        std::erase(remotes, "");
        if (remotes.empty()) return {false, name + " failed: this repository has no remote"};

        std::vector<std::string> args;
        std::string published;
        if (op == RemoteOp::Fetch) {
            args = {"fetch", "--all", "--prune", "--progress"};
        } else if (op == RemoteOp::Pull) {
            args = {"pull", "--progress"};
        } else {
            args = {"push", "--progress"};
            std::string branch = chomp(read(root, {"symbolic-ref", "-q", "--short", "HEAD"}).out);
            if (branch.empty()) return {false, "Push failed: check out a branch first"};
            if (config(root, "branch." + branch + ".merge").empty()) {
                // First push of a new branch: publish it and remember where it went
                std::string remote = config(root, "branch." + branch + ".pushRemote");
                if (remote.empty()) remote = config(root, "remote.pushDefault");
                if (remote.empty()) remote = config(root, "branch." + branch + ".remote");
                if (remote.empty()) {
                    bool origin = std::find(remotes.begin(), remotes.end(), "origin") != remotes.end();
                    remote = origin ? "origin" : remotes.front();
                }
                args.insert(args.end(), {"-u", remote, "refs/heads/" + branch});
                published = remote + "/" + branch;
            }
        }

        std::string partial, last;
        ProcOptions opt = with(cancel);
        opt.merge_stderr = true;
        auto line_done = [&] {
            std::string l = trim(strip_ansi(partial));
            partial.clear();
            if (l.empty()) return;
            last = l;
            if (on_progress) on_progress(l);
        };
        opt.on_output = [&](std::string_view chunk) {
            for (char c : chunk) {
                if (c == '\r' || c == '\n') line_done();
                else partial += c;
            }
        };
        std::vector<std::string> cmd = {"git", "-C", root};
        append(cmd, args);
        auto r = Process::run(cmd, opt);
        line_done();

        if (r.ok()) {
            if (!published.empty()) return {true, "Published to " + published};
            return {true, name + " complete" + (last.empty() ? "" : ": " + last)};
        }
        if (cancel && cancel->cancelled()) return {false, name + " stopped"};
        return stopped(root, r, name);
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
                "@@ -18,11 +18,17 @@ class Renderer {\n"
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
            auto fp = parse_patch("diff --git a/" + f.path + " b/" + f.path + "\n" + raw, false);
            merge_patch(f, std::move(fp.front()));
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
            f.conflict.segments.push_back({false, {"namespace config {\n", "constexpr int kDefaultSidebarWidth = 30;\n"}, -1});
            f.conflict.blocks.push_back({
                "HEAD (feat/sync-renderer)",
                "origin/main",
                {"constexpr int kTargetFps = 120;\n", "constexpr bool kEnableSyncOutput = true;\n"},
                {"constexpr int kTargetFps = 60;\n"},
                {"constexpr int kTargetFps = 60;\n", "constexpr bool kEnableKittyGraphics = true;\n"},
                ConflictChoice::Unresolved
            });
            f.conflict.segments.push_back({true, {}, 0});
            f.conflict.segments.push_back({false, {"} // namespace config\n"}, -1});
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

    static std::string trim(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return "";
        return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
    }

    // Picks the line of git output that best says what went wrong
    static std::string summarize_error(const std::string& raw) {
        std::vector<std::string> lines;
        std::string cur;
        for (char c : strip_ansi(raw) + "\n") {
            if (c != '\n' && c != '\r') { cur += c; continue; }
            if (auto t = trim(cur); !t.empty()) lines.push_back(t);
            cur.clear();
        }
        for (std::string_view want : {"! [", "fatal: ", "error: ", "CONFLICT"})
            for (const auto& l : lines)
                if (l.rfind(want, 0) == 0) return l;
        for (const auto& l : lines) if (l.rfind("hint:", 0) != 0) return l;
        return "git reported no details";
    }

private:
    static ProcOptions with(CancelToken* cancel) {
        ProcOptions o;
        o.cancel = cancel;
        return o;
    }

    static void append(std::vector<std::string>& to, const std::vector<std::string>& more) {
        to.insert(to.end(), more.begin(), more.end());
    }

    // Read-only commands never take the index lock, so they cannot disturb other git
    // processes or wake our own file watcher.
    static ProcResult read(const std::string& root, const std::vector<std::string>& args,
                           CancelToken* cancel = nullptr) {
        std::vector<std::string> cmd = {"git", "--no-optional-locks", "-c", "core.quotepath=false",
                                        "-c", "status.renames=true", "-C", root};
        append(cmd, args);
        return Process::run(cmd, with(cancel));
    }

    static ProcResult write(const std::string& root, const std::vector<std::string>& args,
                            const std::string& input = "", CancelToken* cancel = nullptr) {
        std::vector<std::string> cmd = {"git", "-C", root};
        append(cmd, args);
        ProcOptions o = with(cancel);
        o.input = input;
        o.merge_stderr = true;
        return Process::run(cmd, o);
    }

    // Options that keep the output parseable whatever the user's diff configuration says
    static std::vector<std::string> diff_flags() {
        return {"--patch", "--no-ext-diff", "--no-textconv", "--no-color", "-U3", "--inter-hunk-context=0",
                "-M", "--submodule=short", "--src-prefix=a/", "--dst-prefix=b/"};
    }

    static OpResult finish(const ProcResult& r, std::string ok_msg, const std::string& fail_prefix) {
        if (r.ok()) return {true, std::move(ok_msg)};
        return {false, fail_prefix + summarize_error(r.out)};
    }

    static OpResult stopped(const std::string& root, const ProcResult& r, const std::string& what) {
        if (in_progress(git_dir(root)) != InProgress::None)
            return {false, what + " stopped: resolve and stage, then C to continue or A to abort"};
        return {false, what + " failed: " + summarize_error(r.out)};
    }

    static std::string literal(const std::string& path) { return ":(top,literal)" + path; }

    static std::string shell_quote(const std::string& s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "'\\''";
            else out += c;
        }
        return out + "'";
    }

    static std::string chomp(std::string s) {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        return s;
    }

    static std::vector<std::string> split(const std::string& s, char sep) {
        std::vector<std::string> out;
        size_t i = 0;
        while (true) {
            size_t j = s.find(sep, i);
            out.push_back(s.substr(i, j == std::string::npos ? j : j - i));
            if (j == std::string::npos) return out;
            i = j + 1;
        }
    }

    static std::string strip_ansi(const std::string& s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
                i += 2;
                while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) ++i;
            } else {
                out += s[i];
            }
        }
        return out;
    }

    static std::string config(const std::string& root, const std::string& key) {
        return chomp(read(root, {"config", "--get", key}).out);
    }

    static std::string git_dir(const std::string& root) {
        return chomp(read(root, {"rev-parse", "--absolute-git-dir"}).out);
    }

    static InProgress in_progress(const std::string& dir) {
        auto has = [&](const char* f) {
            std::error_code ec;
            return std::filesystem::exists(dir + "/" + f, ec);
        };
        if (has("rebase-merge")) return InProgress::Rebase;
        if (has("rebase-apply")) return has("rebase-apply/applying") ? InProgress::ApplyMail : InProgress::Rebase;
        if (has("MERGE_HEAD")) return InProgress::Merge;
        if (has("CHERRY_PICK_HEAD")) return InProgress::CherryPick;
        if (has("REVERT_HEAD")) return InProgress::Revert;
        return InProgress::None;
    }

    static bool write_file(const std::string& path, const std::string& content) {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        return !ofs.fail();
    }

    // Describes a working tree path; `store` also saves its content as a git object
    static std::optional<DiscardRecord::State> worktree_state(const std::string& root,
                                                              const std::string& path, bool store) {
        using Kind = DiscardRecord::State::Kind;
        namespace fs = std::filesystem;
        DiscardRecord::State s{};
        std::error_code ec;
        const std::string full = root + "/" + path;
        auto st = fs::symlink_status(full, ec);
        std::string content;
        if (st.type() == fs::file_type::not_found) return s;
        if (fs::is_symlink(st)) {
            s.kind = Kind::Symlink;
            content = fs::read_symlink(full, ec).string();
            if (ec) return std::nullopt;
        } else if (fs::is_regular_file(st)) {
            s.kind = Kind::File;
            s.perms = st.permissions();
            if (!ConflictDocument::read_file(full, content)) return std::nullopt;
        } else {
            s.kind = Kind::Other;
            return s;
        }
        std::vector<std::string> args = {"hash-object", "--stdin"};
        if (store) args.push_back("-w");
        auto r = write(root, args, content);
        s.blob = chomp(r.out);
        if (!r.ok() || s.blob.size() < 40) return std::nullopt;
        return s;
    }

    static OpResult resolve_whole_file(const std::string& root, const ConflictDocument& doc) {
        const std::string lit = literal(doc.path);
        const std::string fail = "Could not resolve " + doc.path + ": ";
        if (doc.whole_choice == ConflictChoice::Both) {
            if (ConflictDocument::has_markers(doc.source))
                return {false, "Conflict markers are still in " + doc.path};
            return finish(write(root, {"add", "-A", "--", lit}), "Resolved with the file on disk", fail);
        }
        const bool ours = doc.whole_choice == ConflictChoice::Ours;
        if (!(ours ? doc.ours_exists : doc.theirs_exists))
            return finish(write(root, {"rm", "-q", "-f", "--", lit}), "Resolved: deleted " + doc.path, fail);
        auto r = write(root, {"checkout", "-q", ours ? "--ours" : "--theirs", "--", lit});
        if (r.ok()) r = write(root, {"add", "--", lit});
        return finish(r, "Resolved & staged " + doc.path, fail);
    }

    // Stages or unstages part of a hunk by computing the file's new index content directly.
    // Unlike a hand-made patch this is exact for CRLF files and missing final newlines.
    static OpResult apply_to_index(const std::string& root, const FileChange& f, const Hunk& h,
                                   const std::function<bool(int)>& picked, std::string ok_msg) {
        const OpResult stale{false, f.path + " changed: press r to refresh and try again"};
        Hunk hunk = h;
        std::string mode, base;

        auto entry = read(root, {"ls-files", "-s", "-z", "--", literal(f.path)});
        if (!entry.out.empty()) {
            auto meta = split(entry.out.substr(0, entry.out.find('\t')), ' ');
            if (meta.size() != 3 || meta[2] != "0") return stale;
            mode = meta[0];
            auto blob = read(root, {"cat-file", "blob", meta[1]});
            if (!blob.ok()) return {false, "Could not read the staged file: " + summarize_error(blob.err)};
            base = std::move(blob.out);
        } else if (f.status == '?') {
            // Read the file through git's clean filters (line endings, LFS) before staging a line
            std::error_code ec;
            auto st = std::filesystem::status(root + "/" + f.path, ec);
            bool exec = (st.permissions() & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
            mode = exec ? "100755" : "100644";
            auto id = write(root, {"hash-object", "-w", "--", f.path});
            if (!id.ok()) return {false, "Stage failed: " + summarize_error(id.out)};
            auto lines = split_lines_keep_eol(read(root, {"cat-file", "blob", chomp(id.out)}).out);
            if (lines.size() < hunk.raw_lines.size()) return stale;
            for (size_t i = 0; i < hunk.raw_lines.size(); ++i) {
                std::string l = lines[i], shown = l, want = hunk.raw_lines[i].text;
                bool eol = !l.empty() && l.back() == '\n';
                if (eol) l.pop_back();
                shown = l;
                if (!shown.empty() && shown.back() == '\r') shown.pop_back();
                if (!want.empty() && want.back() == '\r') want.pop_back();
                if (shown != want) return stale;
                hunk.raw_lines[i].text = l;
                hunk.raw_lines[i].eol = eol;
            }
        } else if (h.staged && h.deleted_file) {
            // Bringing back lines of a file whose deletion is staged
            auto tree = read(root, {"ls-tree", "-z", "HEAD", "--", f.path});
            mode = tree.out.substr(0, tree.out.find(' '));
            if (mode.size() != 6) return stale;
        } else {
            return stale;
        }

        auto next = apply_hunk(base, hunk, h.staged, picked);
        if (!next) return stale;

        ProcResult r;
        if (next->empty() && h.staged && h.new_file) {
            r = write(root, {"reset", "-q", "--", literal(f.path)});
        } else if (next->empty() && !h.staged && h.deleted_file) {
            r = write(root, {"update-index", "--force-remove", "--", f.path});
        } else {
            // "-w --stdin" stores the bytes as they are, without running filters again
            auto id = write(root, {"hash-object", "-w", "--stdin"}, *next);
            if (!id.ok()) return {false, "Stage failed: " + summarize_error(id.out)};
            r = write(root, {"update-index", "--add", "--cacheinfo", mode + "," + chomp(id.out) + "," + f.path});
        }
        return finish(r, std::move(ok_msg), "Stage failed: ");
    }

    static void merge_patch(FileChange& fc, FilePatch&& fp) {
        const int shift = static_cast<int>(fc.hunks.size());
        for (auto& l : fp.lines) {
            if (l.hunk_index >= 0) l.hunk_index += shift;
            fc.lines.push_back(std::move(l));
        }
        for (auto& h : fp.hunks) fc.hunks.push_back(std::move(h));
        fc.additions += fp.additions;
        fc.deletions += fp.deletions;
    }

    // Returns the text after the n-th space (porcelain v2 fields before a path)
    static std::string after_fields(const std::string& row, int n) {
        size_t pos = 0;
        while (n-- > 0) {
            pos = row.find(' ', pos);
            if (pos == std::string::npos) return "";
            ++pos;
        }
        return row.substr(pos);
    }

    static void load_live_repo(const std::string& root, RepoSnapshot& snap, CancelToken* cancel) {
        snap.is_live_git = true;
        snap.repo_path = root;
        snap.repo_name = std::filesystem::path(root).filename().string();
        snap.git_dir = git_dir(root);
        snap.common_dir = chomp(read(root, {"rev-parse", "--git-common-dir"}).out);
        if (!snap.common_dir.empty() && snap.common_dir[0] != '/') snap.common_dir = root + "/" + snap.common_dir;
        snap.in_progress = in_progress(snap.git_dir);

        auto status = read(root, {"status", "--porcelain=v2", "--branch", "--ahead-behind", "-uall", "-z"}, cancel);
        if (!status.ok()) {
            snap.error = summarize_error(status.err);
            return;
        }
        bool any_staged = false, any_unstaged = false;
        std::string oid;
        auto rows = split(status.out, '\0');
        for (size_t i = 0; i < rows.size(); ++i) {
            const std::string& row = rows[i];
            if (row.size() < 3) continue;
            FileChange fc{};
            if (row.rfind("# branch.oid ", 0) == 0) { oid = row.substr(13); continue; }
            if (row.rfind("# branch.head ", 0) == 0) { snap.branch = row.substr(14); continue; }
            if (row.rfind("# branch.ab ", 0) == 0) {
                std::sscanf(row.c_str() + 12, "+%d -%d", &snap.ahead, &snap.behind);
                continue;
            }
            if (row[0] == 'u') {
                fc.path = after_fields(row, 10);
                fc.status = '!';
                fc.is_conflicted = fc.has_unstaged = true;
                fc.conflict = ConflictDocument::parse_file(root + "/" + fc.path, fc.path);
                // DD, AU, UD, UA, DU, AA, UU: which sides still have the file
                std::string xy = row.substr(2, 2);
                fc.conflict.ours_exists = !(xy == "DD" || xy == "UA" || xy == "DU");
                fc.conflict.theirs_exists = !(xy == "DD" || xy == "AU" || xy == "UD");
            } else if (row[0] == '1' || row[0] == '2') {
                const char x = row[2], y = row[3];
                fc.path = after_fields(row, row[0] == '1' ? 8 : 9);
                if (row[0] == '2' && i + 1 < rows.size()) {
                    fc.old_path = rows[++i];
                    if (x == 'C' || y == 'C') fc.old_path.clear(); // The source of a copy is untouched
                }
                fc.is_submodule = row.size() > 6 && row[5] == 'S';
                fc.submodule_commit_changed = fc.is_submodule && row[6] == 'C';
                fc.has_staged = x != '.';
                fc.has_unstaged = y != '.';
                fc.staged = fc.has_staged && !fc.has_unstaged;
                fc.status = fc.has_unstaged ? y : x;
                any_staged |= fc.has_staged;
                any_unstaged |= fc.has_unstaged;
            } else if (row[0] == '?') {
                fc.path = row.substr(2);
                fc.status = '?';
                fc.has_unstaged = fc.preview_pending = true;
            } else {
                continue;
            }
            if (!fc.path.empty()) snap.files.push_back(std::move(fc));
        }
        if (snap.branch == "(detached)") {
            snap.detached = true;
            snap.branch = "detached @ " + oid.substr(0, 7);
        }

        // All staged diffs in one call and all unstaged diffs in one call
        std::unordered_map<std::string, size_t> by_path;
        for (size_t i = 0; i < snap.files.size(); ++i) by_path[snap.files[i].path] = i;
        auto load_diff = [&](bool staged) {
            std::vector<std::string> args = {"diff"};
            if (staged) args.push_back("--cached");
            append(args, diff_flags());
            for (auto& fp : parse_patch(read(root, args, cancel).out, staged)) {
                auto it = by_path.find(fp.path);
                if (it != by_path.end() && !snap.files[it->second].is_conflicted)
                    merge_patch(snap.files[it->second], std::move(fp));
            }
        };
        if (any_staged) load_diff(true);
        if (any_unstaged) load_diff(false);
        for (auto& f : snap.files) {
            if (f.lines.empty() && !f.is_conflicted && !f.preview_pending)
                f.lines.push_back({DiffLine::Kind::Info, 0, 0, -1, -1,
                    f.is_submodule ? "Submodule has changes inside it" : "No text changes to show", {}, {}});
        }

        auto refs = read(root, {"for-each-ref", "--sort=-committerdate", "refs/heads",
            "--format=%(HEAD)%09%(refname:lstrip=2)%09%(upstream:short)"}, cancel);
        for (const auto& row : split(refs.out, '\n')) {
            auto p = split(row, '\t');
            if (p.size() >= 3) snap.branches.push_back({p[1], p[2], p[0] == "*"});
        }

        auto log = read(root, {"log", "-z", "--no-show-signature", "-n", std::to_string(kHistoryLimit),
            "--format=%h%x1f%an%x1f%ar%x1f%s%x1f%D%x1f%P%x1f%H", "HEAD", "--"}, cancel);
        for (const auto& row : split(log.out, '\0')) {
            auto p = split(row, '\x1f');
            if (p.size() < 7) continue;
            CommitInfo ci{};
            ci.hash = p[0]; ci.author = p[1]; ci.when = p[2]; ci.subject = p[3]; ci.refs = p[4];
            ci.is_merge = p[5].find(' ') != std::string::npos;
            ci.lane = ci.is_merge ? 1 : 0;
            ci.full_hash = p[6];
            snap.commits.push_back(std::move(ci));
        }
    }
};

} // namespace git

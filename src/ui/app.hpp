#pragma once

#include "diff/highlighter.hpp"
#include "git/conflict.hpp"
#include "git/rebase.hpp"
#include "git/repo_loader.hpp"
#include "git/watcher.hpp"
#include "git/worker.hpp"
#include "term/canvas.hpp"
#include "term/renderer.hpp"
#include "term/terminal.hpp"
#include "ui/anim.hpp"
#include "ui/fuzzy.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace ui {

class App {
public:
    App(term::Terminal& terminal, git::RepoSnapshot snapshot)
        : terminal_(terminal),
          worker_([&terminal] { terminal.wakeup(); }) {
        auto [w, h] = terminal_.size();
        canvas_.resize(w, h);
        init_commands();
        apply_snapshot(std::move(snapshot), false);
    }

    void run() {
        render_frame();

        while (running_) {
            int timeout_ms = next_poll_timeout_ms(Clock::now());
            auto events = terminal_.poll_events(timeout_ms);
            TimePoint now = Clock::now();

            for (const auto& ev : events) dispatch(ev, now);

            drain_worker_events();
            update_animations(now);
            render_frame();
        }
    }

private:
    enum class Tab { Changes, History };
    enum class Modal { None, Palette, Commit, Branches, Rebase };

    struct CommandItem {
        std::string title;
        std::string shortcut;
        std::string category;
        std::function<void()> action;
    };

    struct ClickTarget {
        term::Rect rect;
        std::function<void()> on_click;
    };

    term::Terminal& terminal_;
    term::Canvas canvas_;
    term::Renderer renderer_;
    git::GitWorker worker_;
    git::RepoWatcher watcher_;
    std::string watched_root_;

    const Theme* theme_ = &kTokyoNight;
    bool using_catppuccin_ = false;
    bool running_ = true;

    git::RepoSnapshot repo_;
    git::CommitDiff active_commit_diff_;
    std::vector<git::DiscardRecord> undo_stack_;

    // A working tree operation in progress ("Commit", "Pull", ...), empty when idle.
    // Quick ones hold back key presses, so fast typing acts on up-to-date content.
    std::string op_label_;
    bool hold_keys_ = false;
    std::deque<term::Event> held_events_;
    bool remote_active_ = false;
    bool quit_requested_ = false;
    TimePoint abort_armed_until_{};

    // Commit message of the commit in progress; put back into the form when it fails
    std::string pending_subject_;
    std::string pending_body_;

    Tab active_tab_ = Tab::Changes;
    int selected_file_ = 0;
    int selected_commit_ = 0;
    int diff_scroll_ = 0;
    int sidebar_scroll_ = 0;
    int history_scroll_ = 0;

    // Diff Line-by-Line interactive cursor mode
    bool focus_diff_ = false;
    int selected_diff_line_ = 0;

    // Active conflict block cursor (when viewing a conflicted file)
    int active_conflict_block_ = 0;

    // Sidebar state & drag-resize
    bool sidebar_visible_ = true;
    int sidebar_width_ = 31;
    bool dragging_divider_ = false;

    // Mouse hover
    int mouse_x_ = -1;
    int mouse_y_ = -1;
    bool mouse_moved_ = false; // Hover picks a list row only when the mouse really moved

    // Unified floating modal state
    Modal modal_ = Modal::None;
    Modal fading_modal_ = Modal::None; // Still drawn while it fades out
    Tween modal_anim_{0.0f};

    // Command Palette
    std::string palette_query_;
    int palette_selected_ = 0;
    std::vector<CommandItem> commands_;

    // Commit Modal
    std::string commit_subject_;
    std::string commit_body_;
    bool commit_focus_body_ = false;

    // Branch Switcher Modal
    std::string branch_query_;
    int branch_selected_ = 0;

    // Visual Interactive Rebase Studio
    git::RebasePlan rebase_plan_;
    int rebase_selected_ = 0;

    // Live streaming remote progress card (Push / Pull / Fetch)
    bool progress_active_ = false;
    std::string progress_op_;
    std::string progress_line_;

    // Toast notification
    std::string toast_text_;
    bool toast_is_error_ = false;
    TimePoint toast_until_{};
    Tween toast_anim_{0.0f};

    int spinner_frame_ = 0;

    std::vector<ClickTarget> click_targets_;
    term::Rect divider_rect_{};
    term::Rect sidebar_rect_{};
    term::Rect stage_rect_{};

    void init_commands() {
        commands_ = {
            {"Commit Staged Changes…", "c", "Git", [this] { open_commit_modal(); }},
            {"Visual Interactive Rebase…", "i", "Git", [this] { open_rebase_modal(); }},
            {"Push to Remote", "P", "Remote", [this] { run_remote(git::RemoteOp::Push); }},
            {"Pull from Remote", "p", "Remote", [this] { run_remote(git::RemoteOp::Pull); }},
            {"Fetch All Remotes", "f", "Remote", [this] { run_remote(git::RemoteOp::Fetch); }},
            {"Switch Branch…", "b", "Git", [this] { open_branch_modal(); }},
            {"Stage / Unstage File (or Line in Diff)", "s", "Git", [this] {
                if (focus_diff_) stage_selected_diff_line();
                else toggle_stage_selected_file();
            }},
            {"Toggle Diff Line Staging Mode", "Enter", "Diff", [this] { enter_diff_focus(); }},
            {"Discard Unstaged Changes (Safe Undo)", "x", "Git", [this] { discard_selected_file(); }},
            {"Undo Last Discard Snapshot", "u", "Git", [this] { undo_last_discard(); }},
            {"Refresh Repository Status", "r", "Git", [this] { refresh(); }},
            {"Continue Merge / Rebase", "C", "Git", [this] { continue_operation(); }},
            {"Abort Merge / Rebase…", "A", "Git", [this] { abort_operation(); }},
            {"Switch to Changes View", "1", "View", [this] { show_tab(Tab::Changes); }},
            {"Switch to Commit History", "2", "View", [this] { show_tab(Tab::History); }},
            {"Toggle Sidebar Panel", "Ctrl+B", "Layout", [this] {
                sidebar_visible_ = !sidebar_visible_;
                show_toast(sidebar_visible_ ? "Sidebar shown" : "Sidebar hidden");
            }},
            {"Switch Theme (Tokyo Night / Catppuccin)", "t", "Theme", [this] {
                using_catppuccin_ = !using_catppuccin_;
                theme_ = using_catppuccin_ ? &kCatppuccinMocha : &kTokyoNight;
                show_toast(std::string("Theme: ") + std::string(theme_->name));
            }},
            {"Quit GitForge", "q", "App", [this] { request_quit(); }},
        };
    }

    // Where the diff cursor is, in terms that survive a reload: the n-th changed line among
    // the staged or among the unstaged ones
    struct CursorAnchor { bool valid = false; bool staged = false; int ordinal = 0; };

    CursorAnchor diff_cursor_anchor() const {
        CursorAnchor a;
        if (!focus_diff_ || repo_.files.empty()) return a;
        const auto& f = current_file();
        if (selected_diff_line_ >= static_cast<int>(f.lines.size())) return a;
        const auto& cur = f.lines[static_cast<size_t>(selected_diff_line_)];
        if (!cur.is_change()) return a;
        a.valid = true;
        a.staged = f.hunks[static_cast<size_t>(cur.hunk_index)].staged;
        for (int i = 0; i < selected_diff_line_; ++i) {
            const auto& l = f.lines[static_cast<size_t>(i)];
            if (l.is_change() && f.hunks[static_cast<size_t>(l.hunk_index)].staged == a.staged) ++a.ordinal;
        }
        return a;
    }

    void restore_diff_cursor(const CursorAnchor& a) {
        if (!a.valid) return;
        const auto& f = current_file();
        int seen = 0, best = -1, any = -1;
        for (int i = 0; i < static_cast<int>(f.lines.size()); ++i) {
            const auto& l = f.lines[static_cast<size_t>(i)];
            if (!l.is_change()) continue;
            if (any < 0) any = i;
            if (f.hunks[static_cast<size_t>(l.hunk_index)].staged != a.staged) continue;
            best = i;
            if (seen++ == a.ordinal) break;
        }
        if (best < 0) best = any;
        if (best < 0) { focus_diff_ = false; return; }
        selected_diff_line_ = best;
        ensure_diff_cursor_visible();
    }

    void apply_snapshot(git::RepoSnapshot snap, bool notify) {
        if (!snap.error.empty()) {
            show_toast("Refresh failed: " + snap.error, true); // Keep showing what we have
            return;
        }
        const CursorAnchor anchor = diff_cursor_anchor();
        std::string prev_file = repo_.files.empty() ? "" : current_file().path;
        std::string prev_commit = repo_.commits.empty() ? "" : current_commit().full_hash;

        for (auto& f : snap.files) {
            if (!f.is_conflicted) continue;
            for (const auto& old : repo_.files)
                if (old.is_conflicted && old.path == f.path) f.conflict.adopt_choices(old.conflict);
        }
        repo_ = std::move(snap);

        auto same_file = std::find_if(repo_.files.begin(), repo_.files.end(),
                                      [&](const auto& f) { return f.path == prev_file; });
        if (same_file != repo_.files.end()) {
            selected_file_ = static_cast<int>(same_file - repo_.files.begin());
            ensure_preview();
            restore_diff_cursor(anchor);
        } else {
            // The file is gone: never leave the line cursor pointing into another file
            selected_file_ = std::clamp(selected_file_, 0, std::max(0, static_cast<int>(repo_.files.size()) - 1));
            reset_file_view();
        }

        auto same_commit = std::find_if(repo_.commits.begin(), repo_.commits.end(), [&](const auto& c) {
            return !prev_commit.empty() && c.full_hash == prev_commit;
        });
        if (same_commit != repo_.commits.end()) {
            selected_commit_ = static_cast<int>(same_commit - repo_.commits.begin());
        } else {
            selected_commit_ = 0;
            history_scroll_ = 0;
            if (active_tab_ == Tab::History) diff_scroll_ = 0;
        }
        clamp_diff_cursor();
        scroll_stage(0);

        if (repo_.is_live_git && repo_.repo_path != watched_root_) {
            watched_root_ = repo_.repo_path;
            // A linked worktree keeps its git data elsewhere
            std::vector<std::string> paths = {watched_root_};
            for (const auto& d : {repo_.git_dir, repo_.common_dir})
                if (d.rfind(watched_root_ + "/", 0) != 0) paths.push_back(d);
            watcher_.start(paths, [this, root = watched_root_] { worker_.request_refresh(root, false); });
        }

        if (active_tab_ == Tab::History) request_selected_commit_diff();
        if (notify) show_toast("Repository refreshed");
    }

    void drain_worker_events() {
        for (auto& ev : worker_.drain_events()) {
            if (auto* sr = std::get_if<git::SnapshotReadyEvent>(&ev)) {
                apply_snapshot(std::move(sr->snapshot), sr->notify_user);
            } else if (auto* cd = std::get_if<git::CommitDiffReadyEvent>(&ev)) {
                active_commit_diff_ = std::move(cd->diff);
            } else if (auto* op = std::get_if<git::OpFinishedEvent>(&ev)) {
                op_finished(*op);
            } else if (std::get_if<git::OpSettledEvent>(&ev)) {
                op_label_.clear();
                hold_keys_ = false;
                while (!hold_keys_ && !held_events_.empty()) {
                    term::Event held = std::move(held_events_.front());
                    held_events_.pop_front();
                    dispatch(held, Clock::now());
                }
            } else if (auto* pr = std::get_if<git::ProgressUpdateEvent>(&ev)) {
                progress_active_ = pr->active;
                progress_op_ = pr->op_name;
                progress_line_ = pr->line;
                if (!pr->active) remote_active_ = false;
            }
        }
        if (quit_requested_ && op_label_.empty() && !remote_active_) running_ = false;
    }

    void op_finished(git::OpFinishedEvent& op) {
        const bool ok = op.outcome.result.ok;
        // Only the reload is left: keep keys until it is there instead of refusing them
        if (op.kind != git::OpKind::Transfer) hold_keys_ = true;
        if (!ok) quit_requested_ = false; // Stay, so the reason can be read
        if (op.outcome.discarded) undo_stack_.push_back(std::move(*op.outcome.discarded));
        if (op.kind == git::OpKind::Undo && ok && !undo_stack_.empty()) undo_stack_.pop_back();
        if (op.kind == git::OpKind::Commit) {
            if (!ok && commit_subject_.empty() && commit_body_.empty()) {
                commit_subject_ = pending_subject_;
                commit_body_ = pending_body_;
                if (modal_ == Modal::None) open_commit_modal();
            }
            pending_subject_.clear();
            pending_body_.clear();
        }
        show_toast(op.outcome.result.message, !ok);
    }

    void request_selected_commit_diff() {
        if (!repo_.is_live_git || repo_.commits.empty()) return;
        const auto& c = current_commit();
        if (active_commit_diff_.hash == c.full_hash) {
            worker_.forget_commit_diff(); // A late answer for another commit must not replace it
            return;
        }
        worker_.request_commit_diff(repo_.repo_path, c.full_hash);
    }

    git::FileChange& current_file() { return repo_.files[static_cast<size_t>(selected_file_)]; }
    const git::FileChange& current_file() const { return repo_.files[static_cast<size_t>(selected_file_)]; }
    const git::CommitInfo& current_commit() const { return repo_.commits[static_cast<size_t>(selected_commit_)]; }

    void ensure_preview() {
        if (repo_.is_live_git && !repo_.files.empty() && current_file().preview_pending)
            git::RepoLoader::load_untracked_preview(repo_.repo_path, current_file());
    }

    void reset_file_view() {
        diff_scroll_ = 0;
        selected_diff_line_ = 0;
        focus_diff_ = false;
        active_conflict_block_ = 0;
        ensure_preview();
    }

    void select_file(int i) {
        selected_file_ = i;
        reset_file_view();
    }

    void show_tab(Tab tab) {
        active_tab_ = tab;
        diff_scroll_ = 0;
        focus_diff_ = false;
        if (tab == Tab::History) request_selected_commit_diff();
    }

    // Rows of the main view below its header
    int stage_rows() const { return std::max(1, stage_rect_.h - (active_tab_ == Tab::History ? 9 : 3)); }

    static int conflict_block_rows(const git::ConflictBlock& b) {
        int base = b.base_lines.empty() ? 0 : 1 + static_cast<int>(b.base_lines.size());
        return 4 + base + static_cast<int>(b.ours_lines.size() + b.theirs_lines.size());
    }

    // Height of the conflict view; with `block` set, the row where that block starts
    static int conflict_rows(const git::ConflictDocument& doc, int block = -1) {
        int y = 0;
        for (const auto& seg : doc.segments) {
            if (seg.is_conflict && seg.block_index == block) return y;
            y += seg.is_conflict ? conflict_block_rows(doc.blocks[static_cast<size_t>(seg.block_index)])
                                 : static_cast<int>(seg.plain_lines.size());
        }
        return y;
    }

    void focus_conflict_block(int block) {
        active_conflict_block_ = block;
        const auto& doc = current_file().conflict;
        if (doc.whole_file()) return;
        int top = conflict_rows(doc, block);
        int rows = conflict_block_rows(doc.blocks[static_cast<size_t>(block)]);
        if (top < diff_scroll_ || top + rows > diff_scroll_ + stage_rows()) diff_scroll_ = std::max(0, top - 2);
        scroll_stage(0);
    }

    int count_staged_files() const {
        int n = 0;
        for (const auto& f : repo_.files) if (f.has_staged || f.staged) ++n;
        return n;
    }

    int count_conflicted_files() const {
        int n = 0;
        for (const auto& f : repo_.files) if (f.is_conflicted) ++n;
        return n;
    }

    bool viewing_conflict_file() const {
        return active_tab_ == Tab::Changes && !repo_.files.empty() &&
               repo_.files[static_cast<size_t>(selected_file_)].is_conflicted;
    }

    void clamp_diff_cursor() {
        if (repo_.files.empty()) {
            selected_diff_line_ = 0;
            focus_diff_ = false;
            return;
        }
        const auto& f = repo_.files[static_cast<size_t>(selected_file_)];
        if (f.lines.empty()) {
            selected_diff_line_ = 0;
        } else {
            selected_diff_line_ = std::clamp(selected_diff_line_, 0, static_cast<int>(f.lines.size()) - 1);
        }
        if (f.is_conflicted) {
            active_conflict_block_ = std::clamp(active_conflict_block_, 0,
                std::max(0, static_cast<int>(f.conflict.blocks.size()) - 1));
        }
    }

    void enter_diff_focus() {
        if (active_tab_ != Tab::Changes || repo_.files.empty()) return;
        ensure_preview();
        const auto& f = repo_.files[static_cast<size_t>(selected_file_)];
        if (f.is_conflicted || !f.has_change_lines()) return;
        focus_diff_ = true;
        // Snap cursor to first '+' or '-' line if currently on a header/context line
        if (selected_diff_line_ >= static_cast<int>(f.lines.size()) ||
            (f.lines[static_cast<size_t>(selected_diff_line_)].kind != git::DiffLine::Kind::Add &&
             f.lines[static_cast<size_t>(selected_diff_line_)].kind != git::DiffLine::Kind::Del)) {
            for (int i = 0; i < static_cast<int>(f.lines.size()); ++i) {
                auto k = f.lines[static_cast<size_t>(i)].kind;
                if (k == git::DiffLine::Kind::Add || k == git::DiffLine::Kind::Del) {
                    selected_diff_line_ = i;
                    break;
                }
            }
        }
        ensure_diff_cursor_visible();
    }

    void ensure_diff_cursor_visible() {
        int view_h = stage_rows();
        if (selected_diff_line_ < diff_scroll_) diff_scroll_ = selected_diff_line_;
        else if (selected_diff_line_ >= diff_scroll_ + view_h) diff_scroll_ = selected_diff_line_ - view_h + 1;
    }

    // ─────────────────── Modals & Toasts ───────────────────

    void show_toast(std::string msg, bool is_error = false) {
        toast_text_ = std::move(msg);
        toast_is_error_ = is_error;
        TimePoint now = Clock::now();
        toast_until_ = now + std::chrono::milliseconds(is_error ? 3400 : 2300);
        toast_anim_.animate_to(1.0f, 150.0f, now);
    }

    void open_palette() {
        modal_ = Modal::Palette;
        palette_query_.clear();
        palette_selected_ = 0;
        modal_anim_.animate_to(1.0f, 140.0f);
    }

    void open_commit_modal() {
        modal_ = Modal::Commit;
        commit_focus_body_ = false;
        modal_anim_.animate_to(1.0f, 140.0f);
    }

    void open_branch_modal() {
        modal_ = Modal::Branches;
        branch_query_.clear();
        branch_selected_ = 0;
        modal_anim_.animate_to(1.0f, 140.0f);
    }

    void open_rebase_modal() {
        if (repo_.in_progress != git::InProgress::None) {
            show_toast(std::string("A ") + git::in_progress_name(repo_.in_progress) +
                       " is in progress: C continues it, A aborts it", true);
            return;
        }
        if (!op_label_.empty()) { ready_for_op(); return; }
        if (repo_.is_live_git) {
            rebase_plan_ = git::RepoLoader::build_rebase_plan(repo_.repo_path, 8);
        } else {
            rebase_plan_ = git::RebasePlan{};
            rebase_plan_.onto_root = true;
            for (auto it = repo_.commits.rbegin(); it != repo_.commits.rend(); ++it) {
                rebase_plan_.entries.push_back({it->hash, it->subject, git::RebaseAction::Pick});
            }
        }
        if (rebase_plan_.entries.empty()) {
            show_toast("No linear commits available to rebase", true);
            return;
        }
        rebase_selected_ = 0;
        modal_ = Modal::Rebase;
        modal_anim_.animate_to(1.0f, 140.0f);
    }

    void close_modal() {
        if (modal_ != Modal::None) fading_modal_ = modal_;
        modal_ = Modal::None;
        modal_anim_.animate_to(0.0f, 110.0f);
    }

    // ─────────────────── Real / Demo Git Actions ───────────────────

    // Working tree operations run one at a time, each on a freshly loaded view
    bool ready_for_op() {
        if (op_label_.empty()) return true;
        show_toast(op_label_ + " is still running", true);
        return false;
    }

    void start_op(std::string label, bool hold_keys, git::OpKind kind,
                  std::function<git::OpOutcome(git::CancelToken*)> fn) {
        op_label_ = std::move(label);
        hold_keys_ = hold_keys;
        worker_.request_op(repo_.repo_path, kind, std::move(fn));
    }

    void refresh() {
        if (repo_.is_live_git) worker_.request_refresh(repo_.repo_path, true);
        else show_toast("Demo mode: nothing to refresh");
    }

    void request_quit() {
        if (quit_requested_ || (op_label_.empty() && !remote_active_)) { running_ = false; return; }
        quit_requested_ = true;
        std::string what = op_label_.empty() ? progress_op_ : op_label_;
        show_toast("Finishing first: " + what + ". Press q or Ctrl+C again to stop it and quit", true);
    }

    void run_remote(git::RemoteOp op) {
        const std::string label = op == git::RemoteOp::Push ? "Pushing" : op == git::RemoteOp::Pull ? "Pulling" : "Fetching";
        if (!repo_.is_live_git) {
            show_toast("Demo mode: " + label + " requires a live Git repo with a remote");
            return;
        }
        if (remote_active_) { show_toast("A remote operation is still running", true); return; }
        if (!ready_for_op()) return;
        remote_active_ = true;
        if (op == git::RemoteOp::Pull) op_label_ = "Pull";
        progress_op_ = label;
        worker_.request_remote_op(repo_.repo_path, op, label);
    }

    void continue_operation() {
        if (repo_.in_progress == git::InProgress::None) { show_toast("Nothing to continue", true); return; }
        if (!ready_for_op()) return;
        start_op("Continue", false, git::OpKind::Generic, [root = repo_.repo_path](git::CancelToken* c) {
            return git::OpOutcome{git::RepoLoader::continue_operation(root, c)};
        });
    }

    void abort_operation() {
        if (repo_.in_progress == git::InProgress::None) { show_toast("Nothing to abort", true); return; }
        if (!ready_for_op()) return;
        if (Clock::now() > abort_armed_until_) {
            abort_armed_until_ = Clock::now() + std::chrono::seconds(4);
            show_toast(std::string("Press A again to abort the ") + git::in_progress_name(repo_.in_progress) +
                       " and lose its resolved conflicts", true);
            return;
        }
        abort_armed_until_ = {};
        start_op("Abort", false, git::OpKind::Generic, [root = repo_.repo_path](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::abort_operation(root)};
        });
    }

    void toggle_stage_selected_file() {
        if (repo_.files.empty()) return;
        auto& f = current_file();
        if (f.is_conflicted) {
            resolve_selected_conflict_file();
            return;
        }
        if (!repo_.is_live_git) {
            f.staged = !f.staged;
            f.has_staged = f.staged;
            f.has_unstaged = !f.staged;
            for (auto& h : f.hunks) h.staged = f.staged;
            show_toast((f.staged ? "Staged " : "Unstaged ") + f.path);
            return;
        }
        if (!ready_for_op()) return;
        start_op("Staging", true, git::OpKind::Generic, [root = repo_.repo_path, f](git::CancelToken*) {
            return git::OpOutcome{f.staged ? git::RepoLoader::unstage_file(root, f)
                                           : git::RepoLoader::stage_file(root, f)};
        });
    }

    void toggle_stage_hunk(int hunk_idx) {
        if (repo_.files.empty()) return;
        auto& f = current_file();
        if (hunk_idx < 0 || hunk_idx >= static_cast<int>(f.hunks.size())) return;

        if (!repo_.is_live_git) {
            auto& h = f.hunks[static_cast<size_t>(hunk_idx)];
            h.staged = !h.staged;
            f.has_staged = f.has_unstaged = false;
            for (const auto& hk : f.hunks) (hk.staged ? f.has_staged : f.has_unstaged) = true;
            f.staged = f.has_staged && !f.has_unstaged;
            show_toast((h.staged ? "Staged hunk #" : "Unstaged hunk #") + std::to_string(hunk_idx + 1));
            return;
        }
        if (!ready_for_op()) return;
        start_op("Staging", true, git::OpKind::Generic, [root = repo_.repo_path, f, hunk_idx](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::stage_hunk(root, f, hunk_idx)};
        });
    }

    void stage_diff_line(int line_idx) {
        if (repo_.files.empty()) return;
        const auto& f = current_file();
        if (line_idx < 0 || line_idx >= static_cast<int>(f.lines.size())) return;
        if (!f.lines[static_cast<size_t>(line_idx)].is_change()) {
            show_toast("Select a + or - line to stage", true);
            return;
        }
        if (!repo_.is_live_git) {
            show_toast("Demo: staged single line #" + std::to_string(line_idx + 1));
            return;
        }
        if (!ready_for_op()) return;
        start_op("Staging", true, git::OpKind::Generic, [root = repo_.repo_path, f, line_idx](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::stage_line(root, f, line_idx)};
        });
    }

    void stage_selected_diff_line() {
        stage_diff_line(selected_diff_line_);
    }

    void set_conflict_choice(int block_idx, git::ConflictChoice choice) {
        if (!viewing_conflict_file()) return;
        auto& doc = current_file().conflict;
        if (doc.whole_file()) {
            doc.whole_choice = choice;
            show_toast(whole_choice_label(doc, choice) + ". Enter to apply");
            return;
        }
        if (block_idx < 0 || block_idx >= static_cast<int>(doc.blocks.size())) return;
        doc.blocks[static_cast<size_t>(block_idx)].choice = choice;
        const char* lbl = (choice == git::ConflictChoice::Ours) ? "Ours"
                        : (choice == git::ConflictChoice::Theirs) ? "Theirs" : "Both";
        show_toast(std::string("Conflict #") + std::to_string(block_idx + 1) + ": accepted " + lbl);
        focus_conflict_block(doc.next_unresolved(block_idx));
    }

    static std::string whole_choice_label(const git::ConflictDocument& doc, git::ConflictChoice c) {
        if (c == git::ConflictChoice::Ours) return doc.ours_exists ? "Keep our version" : "Delete it, as we did";
        if (c == git::ConflictChoice::Theirs) return doc.theirs_exists ? "Take their version" : "Delete it, as they did";
        return "Keep the file as it is on disk";
    }

    void resolve_selected_conflict_file() {
        if (!viewing_conflict_file()) return;
        auto& f = current_file();
        if (!f.conflict.all_resolved()) {
            show_toast("Choose 1, 2 or 3 for every conflict in this file first", true);
            return;
        }
        if (!repo_.is_live_git) {
            f.is_conflicted = false;
            f.status = 'M';
            f.staged = true;
            f.has_staged = true;
            f.has_unstaged = false;
            f.lines = {{git::DiffLine::Kind::Info, 0, 0, -1, -1, "Resolved in demo mode", {}, {}}};
            show_toast("Demo: resolved & staged " + f.path);
            return;
        }
        if (!ready_for_op()) return;
        start_op("Resolving", true, git::OpKind::Generic, [root = repo_.repo_path, doc = f.conflict](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::resolve_conflict_file(root, doc)};
        });
    }

    void execute_rebase_plan() {
        git::RebasePlan plan = rebase_plan_;
        if (auto why = plan.problem(); !why.empty()) { show_toast(why, true); return; }
        if (!ready_for_op()) return;
        close_modal();
        if (!repo_.is_live_git) {
            auto prev = plan.preview();
            repo_.commits.clear();
            for (size_t i = 0; i < prev.size(); ++i) {
                repo_.commits.push_back({"reb0" + std::to_string(i), "You", "just now",
                                         prev[i].label, i == 0 ? ("HEAD -> " + repo_.branch) : "",
                                         0, false, {"Rebased via Visual Rebase Studio"}});
            }
            show_toast("Demo rebase applied (" + std::to_string(prev.size()) + " commits)");
            return;
        }
        start_op("Rebase", false, git::OpKind::Generic, [root = repo_.repo_path, plan](git::CancelToken* c) {
            return git::OpOutcome{git::RepoLoader::execute_rebase(root, plan, c)};
        });
    }

    void submit_commit() {
        if (git::RepoLoader::trim(commit_subject_).empty()) {
            show_toast("Enter a commit subject first", true);
            return;
        }
        if (!repo_.is_live_git) {
            if (count_staged_files() == 0) { show_toast("Nothing staged to commit", true); return; }
            std::erase_if(repo_.files, [](const git::FileChange& f) { return f.staged; });
            select_file(std::clamp(selected_file_, 0, std::max(0, static_cast<int>(repo_.files.size()) - 1)));
            std::string subj = commit_subject_;
            repo_.commits.insert(repo_.commits.begin(),
                {"new01a2", "You", "just now", subj, "HEAD -> " + repo_.branch, 0, false,
                 commit_body_.empty() ? std::vector<std::string>{} : std::vector<std::string>{commit_body_}});
            commit_subject_.clear();
            commit_body_.clear();
            close_modal();
            show_toast("Demo committed: " + subj);
            return;
        }
        if (!ready_for_op()) return;
        pending_subject_.swap(commit_subject_);
        pending_body_.swap(commit_body_);
        commit_subject_.clear();
        commit_body_.clear();
        close_modal();
        start_op("Commit", false, git::OpKind::Commit,
                 [root = repo_.repo_path, subj = pending_subject_, body = pending_body_](git::CancelToken* c) {
            return git::OpOutcome{git::RepoLoader::commit(root, subj, body, c)};
        });
    }

    void switch_branch(const std::string& name) {
        close_modal();
        if (!repo_.is_live_git) {
            repo_.branch = name;
            for (auto& b : repo_.branches) b.is_current = (b.name == name);
            show_toast("Switched to " + name);
            return;
        }
        if (!ready_for_op()) return;
        start_op("Checkout", false, git::OpKind::Generic, [root = repo_.repo_path, name](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::checkout_branch(root, name)};
        });
    }

    void discard_selected_file() {
        if (repo_.files.empty()) return;
        const auto& f = repo_.files[static_cast<size_t>(selected_file_)];
        if (!repo_.is_live_git) {
            show_toast("Demo mode: run in a live Git repo to discard files");
            return;
        }
        if (!f.has_unstaged && f.status != '?') {
            show_toast("File has no unstaged changes to discard", true);
            return;
        }
        if (!ready_for_op()) return;
        start_op("Discard", true, git::OpKind::Discard, [root = repo_.repo_path, f](git::CancelToken*) {
            auto [result, record] = git::RepoLoader::discard_file(root, f);
            return git::OpOutcome{std::move(result), std::move(record)};
        });
    }

    void undo_last_discard() {
        if (!repo_.is_live_git || undo_stack_.empty()) {
            show_toast("Nothing to undo", true);
            return;
        }
        if (!ready_for_op()) return;
        start_op("Undo", true, git::OpKind::Undo, [root = repo_.repo_path, rec = undo_stack_.back()](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::undo_discard(root, rec)};
        });
    }

    // ─────────────────── Timing & Fuzzy Helpers ───────────────────

    int next_poll_timeout_ms(TimePoint now) const {
        if (modal_anim_.active() || toast_anim_.active()) return 16;
        if (worker_.busy() || progress_active_) return 80;
        if (!toast_text_.empty() && toast_anim_.value() > 0.01f) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(toast_until_ - now).count();
            return static_cast<int>(std::clamp<long long>(rem, 1, 3500));
        }
        return -1;
    }

    void update_animations(TimePoint now) {
        modal_anim_.update(now);
        if (worker_.busy() || progress_active_) spinner_frame_ = (spinner_frame_ + 1) % 10;
        if (!toast_text_.empty() && now >= toast_until_ && toast_anim_.target() > 0.5f) {
            toast_anim_.animate_to(0.0f, 180.0f, now);
        }
        toast_anim_.update(now);
        if (toast_anim_.value() <= 0.01f && !toast_anim_.active()) toast_text_.clear();
    }

    std::vector<int> filtered_command_indices() const {
        std::vector<std::vector<std::string_view>> texts;
        for (const auto& c : commands_) texts.push_back({c.title, c.category});
        return fuzzy_filter(texts, palette_query_);
    }

    std::vector<int> filtered_branch_indices() const {
        std::vector<std::vector<std::string_view>> texts;
        for (const auto& b : repo_.branches) texts.push_back({b.name});
        return fuzzy_filter(texts, branch_query_);
    }

    // ─────────────────── Event Handling ───────────────────

    void dispatch(const term::Event& ev, TimePoint now) {
        if (hold_keys_) {
            auto* k = std::get_if<term::KeyEvent>(&ev);
            if ((k && !k->is_ctrl('c')) || std::holds_alternative<term::PasteEvent>(ev)) {
                held_events_.push_back(ev);
                return;
            }
            auto* m = std::get_if<term::MouseEvent>(&ev);
            if (m && m->kind == term::MouseEvent::Kind::Down) return; // The view is about to change
        }
        std::visit([this, now](const auto& e) { handle_event(e, now); }, ev);
    }

    void handle_event(const term::HangupEvent&, TimePoint) { running_ = false; }

    // Pasted text only ever goes into a text field
    void handle_event(const term::PasteEvent& p, TimePoint) {
        auto nl = p.text.find('\n');
        std::string first = p.text.substr(0, nl);
        std::string rest = nl == std::string::npos ? "" : p.text.substr(nl + 1);
        if (modal_ == Modal::Commit) {
            if (commit_focus_body_) { commit_body_ += p.text; return; }
            commit_subject_ += first;
            rest.erase(0, rest.find_first_not_of('\n'));
            commit_body_ += rest;
        } else if (modal_ == Modal::Palette) {
            palette_query_ += first;
            palette_selected_ = 0;
        } else if (modal_ == Modal::Branches) {
            branch_query_ += first;
            branch_selected_ = 0;
        }
    }

    void handle_event(const term::ResizeEvent& e, TimePoint) {
        canvas_.resize(e.w, e.h);
        renderer_.invalidate();
    }

    void handle_event(const term::WakeupEvent&, TimePoint) {}

    void handle_event(const term::KeyEvent& k, TimePoint) {
        if (k.is_ctrl('c')) { request_quit(); return; }

        if (modal_ == Modal::Palette)  { handle_palette_key(k); return; }
        if (modal_ == Modal::Commit)   { handle_commit_key(k);  return; }
        if (modal_ == Modal::Branches) { handle_branch_key(k);  return; }
        if (modal_ == Modal::Rebase)   { handle_rebase_key(k);  return; }

        // Global shortcuts
        if (k.is_ctrl('p') || k.is_char('/')) { open_palette(); return; }
        if (k.is_char('q')) { request_quit(); return; }
        if (k.is_ctrl('b')) {
            sidebar_visible_ = !sidebar_visible_;
            show_toast(sidebar_visible_ ? "Sidebar shown" : "Sidebar hidden");
            return;
        }

        // Diff line-by-line focus mode shortcuts
        if (focus_diff_) {
            if (k.is(term::SpecialKey::Escape) || k.is_char('h') || k.is(term::SpecialKey::Left)) {
                focus_diff_ = false;
                return;
            }
            if (k.is(term::SpecialKey::Down) || k.is_char('j')) {
                move_diff_cursor(1);
                return;
            }
            if (k.is(term::SpecialKey::Up) || k.is_char('k')) {
                move_diff_cursor(-1);
                return;
            }
            if (k.is_char('s') || k.is_char(' ')) {
                stage_selected_diff_line();
                return;
            }
        }

        // 3-Way Conflict Resolver shortcuts when viewing a conflicted file
        if (viewing_conflict_file()) {
            if (k.is_char('1')) { set_conflict_choice(active_conflict_block_, git::ConflictChoice::Ours); return; }
            if (k.is_char('2')) { set_conflict_choice(active_conflict_block_, git::ConflictChoice::Theirs); return; }
            if (k.is_char('3')) { set_conflict_choice(active_conflict_block_, git::ConflictChoice::Both); return; }
            if (k.is(term::SpecialKey::Enter)) { resolve_selected_conflict_file(); return; }
            const auto& doc = current_file().conflict;
            const int n = static_cast<int>(doc.blocks.size());
            if (k.is_char('n') && n > 0) { focus_conflict_block((active_conflict_block_ + 1) % n); return; }
            if (k.is_char('N') && n > 0) { focus_conflict_block((active_conflict_block_ + n - 1) % n); return; }
        }

        if (k.is_char('c')) { open_commit_modal(); }
        else if (k.is_char('b')) { open_branch_modal(); }
        else if (k.is_char('i')) { open_rebase_modal(); }
        else if (k.is_char('P')) { run_remote(git::RemoteOp::Push); }
        else if (k.is_char('p')) { run_remote(git::RemoteOp::Pull); }
        else if (k.is_char('f')) { run_remote(git::RemoteOp::Fetch); }
        else if (k.is_char('x')) { if (active_tab_ == Tab::Changes) discard_selected_file(); }
        else if (k.is_char('u')) { undo_last_discard(); }
        else if (k.is_char('1')) { show_tab(Tab::Changes); }
        else if (k.is_char('2')) { show_tab(Tab::History); }
        else if (k.is_char('t')) {
            using_catppuccin_ = !using_catppuccin_;
            theme_ = using_catppuccin_ ? &kCatppuccinMocha : &kTokyoNight;
            show_toast(std::string("Theme: ") + std::string(theme_->name));
        }
        else if (k.is_char('r')) { refresh(); }
        else if (k.is_char('C')) { continue_operation(); }
        else if (k.is_char('A')) { abort_operation(); }
        else if (k.is_char('s') || k.is_char(' ')) { if (active_tab_ == Tab::Changes) toggle_stage_selected_file(); }
        else if (k.is(term::SpecialKey::Enter) || k.is_char('l') || k.is(term::SpecialKey::Right)) {
            enter_diff_focus();
        }
        else if (k.is(term::SpecialKey::Down) || k.is_char('j')) { move_selection(1); }
        else if (k.is(term::SpecialKey::Up) || k.is_char('k')) { move_selection(-1); }
        else if (k.is(term::SpecialKey::PageDown) || k.is_ctrl('d')) { page(1); }
        else if (k.is(term::SpecialKey::PageUp) || k.is_ctrl('u')) { page(-1); }
        else if (k.is(term::SpecialKey::Tab)) {
            show_tab(active_tab_ == Tab::Changes ? Tab::History : Tab::Changes);
        }
    }

    void handle_palette_key(const term::KeyEvent& k) {
        auto matches = filtered_command_indices();
        if (k.is(term::SpecialKey::Escape) || k.is_ctrl('p')) close_modal();
        else if (k.is(term::SpecialKey::Down) || k.is_ctrl('n')) {
            if (!matches.empty()) palette_selected_ = (palette_selected_ + 1) % static_cast<int>(matches.size());
        } else if (k.is(term::SpecialKey::Up) || k.is_ctrl('k')) {
            if (!matches.empty()) palette_selected_ = (palette_selected_ - 1 + static_cast<int>(matches.size())) % static_cast<int>(matches.size());
        } else if (k.is(term::SpecialKey::Enter)) {
            if (!matches.empty()) {
                int idx = matches[static_cast<size_t>(std::clamp(palette_selected_, 0, static_cast<int>(matches.size()) - 1))];
                close_modal();
                commands_[static_cast<size_t>(idx)].action();
            }
        } else if (k.is(term::SpecialKey::Backspace)) {
            term::pop_back_utf8(palette_query_);
            palette_selected_ = 0;
        } else if (k.is_text()) {
            term::append_utf8(palette_query_, k.code);
            palette_selected_ = 0;
        }
    }

    void handle_commit_key(const term::KeyEvent& k) {
        if (k.is(term::SpecialKey::Escape)) close_modal();
        else if (k.is(term::SpecialKey::Tab)) commit_focus_body_ = !commit_focus_body_;
        else if (k.is(term::SpecialKey::Enter)) submit_commit();
        else if (k.is(term::SpecialKey::Backspace)) {
            auto& target = commit_focus_body_ ? commit_body_ : commit_subject_;
            term::pop_back_utf8(target);
        } else if (k.is_text()) {
            auto& target = commit_focus_body_ ? commit_body_ : commit_subject_;
            term::append_utf8(target, k.code);
        }
    }

    void handle_branch_key(const term::KeyEvent& k) {
        auto matches = filtered_branch_indices();
        if (k.is(term::SpecialKey::Escape)) close_modal();
        else if (k.is(term::SpecialKey::Down) || k.is_ctrl('n')) {
            if (!matches.empty()) branch_selected_ = (branch_selected_ + 1) % static_cast<int>(matches.size());
        } else if (k.is(term::SpecialKey::Up) || k.is_ctrl('k')) {
            if (!matches.empty()) branch_selected_ = (branch_selected_ - 1 + static_cast<int>(matches.size())) % static_cast<int>(matches.size());
        } else if (k.is(term::SpecialKey::Enter)) {
            if (!matches.empty()) {
                int idx = matches[static_cast<size_t>(std::clamp(branch_selected_, 0, static_cast<int>(matches.size()) - 1))];
                switch_branch(repo_.branches[static_cast<size_t>(idx)].name);
            }
        } else if (k.is(term::SpecialKey::Backspace)) {
            term::pop_back_utf8(branch_query_);
            branch_selected_ = 0;
        } else if (k.is_text()) {
            term::append_utf8(branch_query_, k.code);
            branch_selected_ = 0;
        }
    }

    void handle_rebase_key(const term::KeyEvent& k) {
        int n = static_cast<int>(rebase_plan_.entries.size());
        if (n == 0) { close_modal(); return; }

        if (k.is(term::SpecialKey::Escape)) {
            close_modal();
        } else if (k.is(term::SpecialKey::Enter)) {
            execute_rebase_plan();
        } else if (k.is_char('J') || (k.is(term::SpecialKey::Down) && k.shift)) {
            if (rebase_selected_ + 1 < n) {
                std::swap(rebase_plan_.entries[static_cast<size_t>(rebase_selected_)],
                          rebase_plan_.entries[static_cast<size_t>(rebase_selected_ + 1)]);
                ++rebase_selected_;
            }
        } else if (k.is_char('K') || (k.is(term::SpecialKey::Up) && k.shift)) {
            if (rebase_selected_ > 0) {
                std::swap(rebase_plan_.entries[static_cast<size_t>(rebase_selected_)],
                          rebase_plan_.entries[static_cast<size_t>(rebase_selected_ - 1)]);
                --rebase_selected_;
            }
        } else if (k.is(term::SpecialKey::Down) || k.is_char('j')) {
            rebase_selected_ = std::clamp(rebase_selected_ + 1, 0, n - 1);
        } else if (k.is(term::SpecialKey::Up) || k.is_char('k')) {
            rebase_selected_ = std::clamp(rebase_selected_ - 1, 0, n - 1);
        } else if (k.is_char('p')) {
            rebase_plan_.entries[static_cast<size_t>(rebase_selected_)].action = git::RebaseAction::Pick;
        } else if (k.is_char('s')) {
            rebase_plan_.entries[static_cast<size_t>(rebase_selected_)].action = git::RebaseAction::Squash;
        } else if (k.is_char('f')) {
            rebase_plan_.entries[static_cast<size_t>(rebase_selected_)].action = git::RebaseAction::Fixup;
        } else if (k.is_char('d')) {
            rebase_plan_.entries[static_cast<size_t>(rebase_selected_)].action = git::RebaseAction::Drop;
        } else if (k.is_char(' ')) {
            auto& act = rebase_plan_.entries[static_cast<size_t>(rebase_selected_)].action;
            act = git::next_rebase_action(act);
        }
    }

    void handle_event(const term::MouseEvent& m, TimePoint) {
        mouse_x_ = m.x;
        mouse_y_ = m.y;
        mouse_moved_ = true;

        if (m.kind == term::MouseEvent::Kind::Move) {
            if (dragging_divider_) {
                int max_w = std::max(20, canvas_.width() / 2);
                sidebar_width_ = std::clamp(m.x, 18, max_w);
            }
            return;
        }
        if (m.kind == term::MouseEvent::Kind::Up) { dragging_divider_ = false; return; }
        if (m.kind == term::MouseEvent::Kind::WheelUp) {
            if (modal_ == Modal::None) {
                if (sidebar_rect_.contains(m.x, m.y)) sidebar_offset() = std::max(0, sidebar_offset() - 2);
                else scroll_stage(-3);
            }
            return;
        }
        if (m.kind == term::MouseEvent::Kind::WheelDown) {
            if (modal_ == Modal::None) {
                if (sidebar_rect_.contains(m.x, m.y)) sidebar_offset() += 2;
                else scroll_stage(3);
            }
            return;
        }
        if (m.kind == term::MouseEvent::Kind::Down && m.button == 0) {
            if (modal_ == Modal::None && sidebar_visible_ && divider_rect_.contains(m.x, m.y)) {
                dragging_divider_ = true;
                return;
            }
            for (auto it = click_targets_.rbegin(); it != click_targets_.rend(); ++it) {
                if (it->rect.contains(m.x, m.y)) {
                    it->on_click();
                    return;
                }
            }
            if (modal_ != Modal::None) close_modal();
        }
    }

    int& sidebar_offset() { return active_tab_ == Tab::Changes ? sidebar_scroll_ : history_scroll_; }

    // Moves the sidebar just enough to show row i
    void reveal_in_sidebar(int i) {
        int rows = std::max(1, sidebar_rect_.h - 3);
        int& off = sidebar_offset();
        if (i < off) off = i;
        else if (i >= off + rows) off = i - rows + 1;
    }

    void move_selection(int delta) {
        if (active_tab_ == Tab::Changes && !repo_.files.empty()) {
            int next = std::clamp(selected_file_ + delta, 0, static_cast<int>(repo_.files.size()) - 1);
            if (next != selected_file_) select_file(next);
            reveal_in_sidebar(selected_file_);
        } else if (active_tab_ == Tab::History && !repo_.commits.empty()) {
            int next = std::clamp(selected_commit_ + delta, 0, static_cast<int>(repo_.commits.size()) - 1);
            if (next != selected_commit_) {
                selected_commit_ = next;
                diff_scroll_ = 0;
                request_selected_commit_diff();
            }
            reveal_in_sidebar(selected_commit_);
        }
    }

    void page(int dir) {
        int rows = std::max(1, stage_rows() - 2);
        if (focus_diff_) move_diff_cursor(dir * rows);
        else scroll_stage(dir * rows);
    }

    void move_diff_cursor(int delta) {
        if (repo_.files.empty()) return;
        int n = static_cast<int>(repo_.files[static_cast<size_t>(selected_file_)].lines.size());
        if (n <= 0) return;
        selected_diff_line_ = std::clamp(selected_diff_line_ + delta, 0, n - 1);
        ensure_diff_cursor_visible();
    }

    void scroll_stage(int delta) {
        int total = 0;
        if (active_tab_ == Tab::Changes && !repo_.files.empty()) {
            const auto& f = current_file();
            total = f.is_conflicted ? conflict_rows(f.conflict) : static_cast<int>(f.lines.size());
        } else if (active_tab_ == Tab::History) {
            total = static_cast<int>(active_commit_diff_.lines.size());
        }
        int max_scroll = std::max(0, total - stage_rows());
        diff_scroll_ = std::clamp(diff_scroll_ + delta, 0, max_scroll);
    }

    // ─────────────────── Rendering ───────────────────

    void render_frame() {
        click_targets_.clear();
        const int w = canvas_.width();
        const int h = canvas_.height();
        canvas_.clear(theme_->bg_canvas);
        if (w < 40 || h < 14) {
            canvas_.draw_text(1, h / 2, "Terminal too small (needs 40x14)", theme_->text_primary);
            renderer_.present(canvas_);
            return;
        }

        render_top_bar(w);
        render_workspace(w, h);
        render_bottom_bar(w, h);

        if (modal_anim_.value() > 0.02f) {
            const size_t live_targets = click_targets_.size();
            const Modal shown = modal_ != Modal::None ? modal_ : fading_modal_;
            if (shown == Modal::Commit)        render_commit_modal(w, h);
            else if (shown == Modal::Branches) render_branch_modal(w, h);
            else if (shown == Modal::Rebase)   render_rebase_modal(w, h);
            else if (shown == Modal::Palette)  render_command_palette(w, h);
            // A dialog that is fading out can no longer be clicked
            if (modal_ == Modal::None) click_targets_.erase(click_targets_.begin() + static_cast<long>(live_targets), click_targets_.end());
        }

        // On top of dialogs, because it often says what is wrong in one
        const bool toast = toast_anim_.value() > 0.02f && !toast_text_.empty();
        if (toast) render_toast(w, h);
        else if (progress_active_) render_progress_card(w, h);

        mouse_moved_ = false;
        renderer_.present(canvas_);
    }

    void render_top_bar(int w) {
        static constexpr std::string_view kSpin[10] = {
            "⠋","⠙","⠹","⠸","⠼","⠴","⠦","⠧","⠇","⠏"
        };

        canvas_.fill_rect({0, 0, w, 2}, theme_->bg_bar);
        canvas_.draw_hline(0, 1, w, theme_->divider);

        int x = 2;
        if (worker_.busy() || progress_active_) {
            x = canvas_.draw_text(x, 0, kSpin[static_cast<size_t>(spinner_frame_)], theme_->cyan, term::StyleBold) + 1;
            x = canvas_.draw_text(x, 0, "GitForge", theme_->accent, term::StyleBold) + 2;
        } else {
            x = canvas_.draw_text(x, 0, "◆ GitForge", theme_->accent, term::StyleBold) + 2;
        }

        // Clickable branch switcher pill
        std::string branch_label = "⎇ " + repo_.branch;
        if (repo_.ahead > 0)  branch_label += " ↑" + std::to_string(repo_.ahead);
        if (repo_.behind > 0) branch_label += " ↓" + std::to_string(repo_.behind);
        int bw = std::min(term::Canvas::utf8_cols(branch_label) + 2, std::max(12, w / 3));
        term::Rect br{x, 0, bw, 1};
        bool br_hover = (modal_ == Modal::None) && br.contains(mouse_x_, mouse_y_);
        canvas_.fill_rect(br, theme_->bg_elevated);
        if (br_hover) canvas_.fill_rect(br, theme_->hover_tint);
        canvas_.draw_text_clipped(x + 1, 0, bw - 2, branch_label, theme_->cyan);
        click_targets_.push_back({br, [this] { open_branch_modal(); }});
        x = br.right() + 2;

        // Active merge / rebase warning pill
        int conflicts = count_conflicted_files();
        if (repo_.in_progress != git::InProgress::None || conflicts > 0) {
            std::string badge = "! ";
            if (repo_.in_progress != git::InProgress::None) {
                for (const char* p = git::in_progress_name(repo_.in_progress); *p; ++p)
                    badge += static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
                badge += conflicts > 0 ? ": " : " (C/A)";
            }
            if (conflicts > 0) badge += std::to_string(conflicts) + (conflicts == 1 ? " CONFLICT" : " CONFLICTS");
            auto mr = canvas_.draw_pill(x, 0, badge, theme_->accent_fg, theme_->red, term::StyleBold);
            x = mr.right() + 2;
        }

        auto draw_tab = [&](std::string_view label, Tab tab) {
            bool active = (active_tab_ == tab);
            int tw = term::Canvas::utf8_cols(label) + 2;
            term::Rect r{x, 0, tw, 1};
            bool hovered = (modal_ == Modal::None) && r.contains(mouse_x_, mouse_y_);
            canvas_.fill_rect(r, active ? theme_->accent : theme_->bg_bar);
            if (!active && hovered) canvas_.fill_rect(r, theme_->hover_tint);
            canvas_.draw_text(x + 1, 0, label, active ? theme_->accent_fg : theme_->text_secondary,
                              active ? term::StyleBold : term::StyleNone);
            click_targets_.push_back({r, [this, tab] {
                show_tab(tab);
            }});
            x += tw + 1;
        };

        draw_tab("Changes (" + std::to_string(repo_.files.size()) + ")", Tab::Changes);
        draw_tab("History", Tab::History);

        // Right-aligned action pills: [ ↑ Push ] [ ↓ Pull ] [ Commit ] [ ⌘ Ctrl+P ]
        int rx = w - 2;
        auto draw_right_btn = [&](std::string_view lbl, Rgba bg, Rgba fg, uint16_t st, std::function<void()> fn) {
            int cw = term::Canvas::utf8_cols(lbl) + 2;
            if (rx - cw <= x + 1) return;
            term::Rect r{rx - cw, 0, cw, 1};
            bool hov = (modal_ == Modal::None) && r.contains(mouse_x_, mouse_y_);
            canvas_.fill_rect(r, bg);
            if (hov) canvas_.fill_rect(r, theme_->hover_tint);
            canvas_.draw_text(r.x + 1, 0, lbl, fg, st);
            click_targets_.push_back({r, std::move(fn)});
            rx = r.x - 1;
        };

        draw_right_btn("⌘ Ctrl+P", theme_->bg_elevated, theme_->text_secondary, term::StyleNone,
                       [this] { open_palette(); });

        int staged_cnt = count_staged_files();
        std::string cmt_lbl = staged_cnt > 0 ? ("✓ Commit (" + std::to_string(staged_cnt) + ")") : "Commit";
        draw_right_btn(cmt_lbl, staged_cnt > 0 ? theme_->green : theme_->bg_elevated,
                       staged_cnt > 0 ? theme_->accent_fg : theme_->text_secondary,
                       staged_cnt > 0 ? term::StyleBold : term::StyleNone,
                       [this] { open_commit_modal(); });

        draw_right_btn("↑ Push", theme_->bg_elevated, theme_->accent, term::StyleNone,
                       [this] { run_remote(git::RemoteOp::Push); });
        draw_right_btn("↓ Pull", theme_->bg_elevated, theme_->purple, term::StyleNone,
                       [this] { run_remote(git::RemoteOp::Pull); });
    }

    void render_workspace(int w, int h) {
        const int top_y = 2;
        const int body_h = h - 3;

        int sb_w = sidebar_visible_ ? std::clamp(sidebar_width_, 18, std::max(18, w / 2)) : 0;
        sidebar_rect_ = {0, top_y, sb_w, body_h};
        divider_rect_ = {sb_w, top_y, sidebar_visible_ ? 1 : 0, body_h};
        stage_rect_   = {sidebar_visible_ ? sb_w + 1 : 0, top_y,
                         w - (sidebar_visible_ ? sb_w + 1 : 0), body_h};

        if (sidebar_visible_) {
            render_sidebar();
            bool div_hot = dragging_divider_ || (modal_ == Modal::None && divider_rect_.contains(mouse_x_, mouse_y_));
            canvas_.draw_vline(sb_w, top_y, body_h, div_hot ? theme_->divider_active : theme_->divider);
        }

        if (active_tab_ == Tab::Changes) {
            if (viewing_conflict_file()) render_conflict_stage();
            else render_diff_stage();
        } else {
            render_history_stage();
        }
    }

    void render_sidebar() {
        canvas_.set_clip(sidebar_rect_);
        canvas_.fill_rect(sidebar_rect_, theme_->bg_sidebar);

        int x = sidebar_rect_.x + 2;
        int y = sidebar_rect_.y + 1;
        int inner_w = sidebar_rect_.w - 4;

        if (active_tab_ == Tab::Changes) {
            canvas_.draw_text(x, y, "WORKING TREE", theme_->text_muted, term::StyleBold);
            y += 2;

            if (repo_.files.empty()) {
                canvas_.draw_text(x, y, "✓ Working tree clean", theme_->green);
                canvas_.reset_clip();
                return;
            }

            int max_rows = std::max(1, sidebar_rect_.bottom() - y);
            sidebar_scroll_ = std::clamp(sidebar_scroll_, 0,
                                         std::max(0, static_cast<int>(repo_.files.size()) - max_rows));

            for (int i = sidebar_scroll_; i < static_cast<int>(repo_.files.size()) && y < sidebar_rect_.bottom(); ++i) {
                const auto& f = repo_.files[static_cast<size_t>(i)];
                term::Rect row{sidebar_rect_.x + 1, y, sidebar_rect_.w - 2, 1};
                bool selected = (i == selected_file_);
                bool hovered = (modal_ == Modal::None) && row.contains(mouse_x_, mouse_y_);

                if (selected) canvas_.fill_rect(row, theme_->bg_selected);
                else if (hovered) canvas_.fill_rect(row, theme_->hover_tint);
                if (selected) canvas_.draw_glyph(row.x, y, "▎", focus_diff_ ? theme_->text_muted : theme_->accent);

                if (f.is_conflicted) {
                    canvas_.draw_glyph(row.x + 1, y, "!", theme_->red, term::StyleBold);
                    canvas_.draw_text(row.x + 3, y, "!", theme_->red, term::StyleBold);
                } else {
                    std::string_view dot = f.staged ? "●" : (f.has_staged ? "◐" : "○");
                    Rgba dot_fg = f.staged ? theme_->green : (f.has_staged ? theme_->cyan : theme_->text_muted);
                    canvas_.draw_glyph(row.x + 1, y, dot, dot_fg);

                    Rgba st_color = (f.status == 'A' || f.status == '?') ? theme_->green
                                  : (f.status == 'D') ? theme_->red : theme_->yellow;
                    canvas_.draw_text(row.x + 3, y, std::string(1, f.status), st_color, term::StyleBold);
                }

                std::string display = f.path;
                if (auto slash = display.rfind('/'); slash != std::string::npos && inner_w < 28) {
                    display = display.substr(slash + 1);
                }
                canvas_.draw_text_clipped(row.x + 5, y, std::max(1, row.w - 6), display,
                                          f.is_conflicted ? theme_->red
                                          : (selected ? theme_->text_primary : theme_->text_secondary),
                                          selected ? term::StyleBold : term::StyleNone);

                click_targets_.push_back({row, [this, i] {
                    select_file(i);
                }});
                ++y;
            }
        } else {
            canvas_.draw_text(x, y, "COMMIT GRAPH", theme_->text_muted, term::StyleBold);
            // Interactive rebase button right-aligned in sidebar header
            if (inner_w > 22) {
                term::Rect rb{sidebar_rect_.right() - 10, y, 8, 1};
                canvas_.fill_rect(rb, theme_->bg_elevated);
                if (modal_ == Modal::None && rb.contains(mouse_x_, mouse_y_)) canvas_.fill_rect(rb, theme_->hover_tint);
                canvas_.draw_text(rb.x + 1, y, "Rebase", theme_->purple, term::StyleBold);
                click_targets_.push_back({rb, [this] { open_rebase_modal(); }});
            }
            y += 2;

            int max_rows = std::max(1, sidebar_rect_.bottom() - y);
            history_scroll_ = std::clamp(history_scroll_, 0,
                                         std::max(0, static_cast<int>(repo_.commits.size()) - max_rows));
            for (int i = history_scroll_; i < static_cast<int>(repo_.commits.size()) && y < sidebar_rect_.bottom(); ++i) {
                const auto& c = repo_.commits[static_cast<size_t>(i)];
                term::Rect row{sidebar_rect_.x + 1, y, sidebar_rect_.w - 2, 1};
                bool selected = (i == selected_commit_);
                bool hovered = (modal_ == Modal::None) && row.contains(mouse_x_, mouse_y_);

                if (selected) canvas_.fill_rect(row, theme_->bg_selected);
                else if (hovered) canvas_.fill_rect(row, theme_->hover_tint);
                if (selected) canvas_.draw_glyph(row.x, y, "▎", theme_->accent);

                if (c.lane == 0) canvas_.draw_text(row.x + 1, y, "● ", theme_->accent);
                else             canvas_.draw_text(row.x + 1, y, "│●", theme_->purple);

                canvas_.draw_text_clipped(row.x + 4, y, std::max(1, row.w - 5), c.subject,
                                          selected ? theme_->text_primary : theme_->text_secondary,
                                          selected ? term::StyleBold : term::StyleNone);

                click_targets_.push_back({row, [this, i] {
                    selected_commit_ = i;
                    diff_scroll_ = 0;
                    request_selected_commit_diff();
                }});
                ++y;
            }
        }

        canvas_.reset_clip();
    }

    void draw_highlighted_code_line(int x, int y, int max_w, const git::DiffLine& dl, diff::Language lang) {
        auto tokens = diff::SyntaxHighlighter::highlight_line(dl.text, lang);
        const Rgba word_bg = (dl.kind == git::DiffLine::Kind::Add) ? theme_->diff_add_word_bg
                           : (dl.kind == git::DiffLine::Kind::Del) ? theme_->diff_del_word_bg
                           : Rgba{0, 0, 0, 0};
        const bool has_word_hl = (dl.word_hl.end > dl.word_hl.start) && (word_bg.a > 0);

        int col = 0;
        for (const auto& tok : tokens) {
            Rgba fg = theme_->token_color(tok.kind);
            uint16_t style = (tok.kind == diff::TokenKind::Comment) ? term::StyleItalic : term::StyleNone;
            size_t t_end = tok.start + tok.len;

            for (size_t pos = tok.start; pos < t_end && col < max_w; ) {
                bool in_word = has_word_hl && (pos >= dl.word_hl.start && pos < dl.word_hl.end);
                Rgba bg = in_word ? word_bg : Rgba{0, 0, 0, 0};
                uint16_t st = in_word ? static_cast<uint16_t>(style | term::StyleBold) : style;
                col = canvas_.draw_next(x + col, y, dl.text, pos, x + max_w, fg, st, bg) - x;
            }
        }
    }

    void draw_highlighted_code_line(int x, int y, int max_w, const git::DiffLine& dl) {
        draw_highlighted_code_line(x, y, max_w, dl, dl.lang);
    }

    void render_diff_stage() {
        canvas_.set_clip(stage_rect_);
        const int x0 = stage_rect_.x + 2;
        const int content_w = std::max(10, stage_rect_.w - 4);

        if (repo_.files.empty()) {
            int cy = stage_rect_.y + stage_rect_.h / 2 - 1;
            canvas_.draw_text(x0 + 2, cy, "✓ No uncommitted changes in " + repo_.repo_name,
                              theme_->green, term::StyleBold);
            canvas_.draw_text(x0 + 2, cy + 2, "Press 2 for History, i for Visual Rebase, P to Push, or Ctrl+P for Commands.",
                              theme_->text_secondary);
            canvas_.reset_clip();
            return;
        }

        const auto& f = current_file();

        // File header strip
        int hy = stage_rect_.y + 1;
        int title_end = canvas_.draw_text_clipped(x0, hy, content_w - 42, f.path, theme_->text_primary, term::StyleBold);
        if (focus_diff_) {
            canvas_.draw_pill(title_end + 2, hy, "LINE MODE (s: stage line, Esc: files)",
                              theme_->accent_fg, theme_->accent, term::StyleBold);
        }

        int rx = stage_rect_.right() - 2;
        std::string stage_btn_lbl = f.staged ? "✓ Staged" : "+ Stage File";
        int bw = term::Canvas::utf8_cols(stage_btn_lbl) + 2;
        term::Rect btn_r{rx - bw, hy, bw, 1};
        bool btn_hover = (modal_ == Modal::None) && btn_r.contains(mouse_x_, mouse_y_);
        canvas_.fill_rect(btn_r, f.staged ? theme_->green : theme_->bg_elevated);
        if (btn_hover) canvas_.fill_rect(btn_r, theme_->hover_tint);
        canvas_.draw_text(btn_r.x + 1, hy, stage_btn_lbl,
                          f.staged ? theme_->accent_fg : theme_->text_primary, term::StyleBold);
        click_targets_.push_back({btn_r, [this] { toggle_stage_selected_file(); }});

        std::string add_s = "+" + std::to_string(f.additions);
        std::string del_s = "-" + std::to_string(f.deletions);
        int stats_x = btn_r.x - static_cast<int>(add_s.size() + del_s.size()) - 4;
        if (stats_x > title_end + 4 && !focus_diff_) {
            int p = canvas_.draw_text(stats_x, hy, add_s, theme_->green, term::StyleBold);
            canvas_.draw_text(p + 1, hy, del_s, theme_->red, term::StyleBold);
        }

        canvas_.draw_hline(x0, hy + 1, content_w, theme_->divider);

        int y = hy + 2;
        const int bottom_y = stage_rect_.bottom();
        for (int i = diff_scroll_; i < static_cast<int>(f.lines.size()) && y < bottom_y; ++i) {
            const auto& dl = f.lines[static_cast<size_t>(i)];
            term::Rect line_r{stage_rect_.x + 1, y, stage_rect_.w - 2, 1};
            bool is_cursor = focus_diff_ && (i == selected_diff_line_);
            bool is_hovered = (modal_ == Modal::None) && line_r.contains(mouse_x_, mouse_y_);

            if (dl.kind == git::DiffLine::Kind::HunkHeader) {
                canvas_.fill_rect(line_r, theme_->diff_hunk_bg);
                if (is_cursor) canvas_.draw_glyph(line_r.x, y, "▸", theme_->accent, term::StyleBold);
                canvas_.draw_text_clipped(x0, y, content_w - 20, dl.text, theme_->purple, term::StyleItalic);

                int hk_idx = dl.hunk_index;
                bool hk_staged = (hk_idx >= 0 && hk_idx < static_cast<int>(f.hunks.size()))
                                 && f.hunks[static_cast<size_t>(hk_idx)].staged;
                std::string hl = hk_staged ? "✓ Unstage Hunk" : "+ Stage Hunk";
                int hbw = term::Canvas::utf8_cols(hl) + 2;
                term::Rect hbr{stage_rect_.right() - 2 - hbw, y, hbw, 1};
                bool h_hover = (modal_ == Modal::None) && hbr.contains(mouse_x_, mouse_y_);
                canvas_.fill_rect(hbr, hk_staged ? theme_->green : theme_->bg_selected);
                if (h_hover) canvas_.fill_rect(hbr, theme_->hover_tint);
                canvas_.draw_text(hbr.x + 1, y, hl, hk_staged ? theme_->accent_fg : theme_->cyan, term::StyleBold);
                click_targets_.push_back({hbr, [this, hk_idx] { toggle_stage_hunk(hk_idx); }});
            } else if (dl.kind == git::DiffLine::Kind::Info) {
                canvas_.draw_text_clipped(x0, y, content_w, dl.text, theme_->text_muted, term::StyleItalic);
            } else {
                Rgba row_bg = (dl.kind == git::DiffLine::Kind::Add) ? theme_->diff_add_bg
                            : (dl.kind == git::DiffLine::Kind::Del) ? theme_->diff_del_bg
                            : theme_->bg_canvas;
                if (row_bg != theme_->bg_canvas) canvas_.fill_rect(line_r, row_bg);
                if (is_cursor) canvas_.fill_rect(line_r, theme_->accent.with_alpha(38));
                else if (is_hovered) canvas_.fill_rect(line_r, theme_->hover_tint);

                if (is_cursor) canvas_.draw_glyph(line_r.x, y, "▸", theme_->accent, term::StyleBold);

                char gutter[20];
                if (dl.kind == git::DiffLine::Kind::Add)
                    std::snprintf(gutter, sizeof(gutter), "     %4d + ", dl.new_line);
                else if (dl.kind == git::DiffLine::Kind::Del)
                    std::snprintf(gutter, sizeof(gutter), "%4d      - ", dl.old_line);
                else
                    std::snprintf(gutter, sizeof(gutter), "%4d %4d   ", dl.old_line, dl.new_line);

                Rgba sign_fg = (dl.kind == git::DiffLine::Kind::Add) ? theme_->green
                             : (dl.kind == git::DiffLine::Kind::Del) ? theme_->red
                             : theme_->text_muted;
                canvas_.draw_text(x0, y, gutter, sign_fg);

                bool can_stage_line = (dl.kind == git::DiffLine::Kind::Add || dl.kind == git::DiffLine::Kind::Del);
                int code_w = std::max(1, content_w - 12 - ((is_cursor || is_hovered) && can_stage_line ? 16 : 0));
                draw_highlighted_code_line(x0 + 12, y, code_w, dl);

                // Click any +/- line to focus it, or click the inline [+ Line] pill to stage just that line!
                if (can_stage_line) {
                    click_targets_.push_back({line_r, [this, i] {
                        focus_diff_ = true;
                        selected_diff_line_ = i;
                    }});

                    if (is_cursor || is_hovered) {
                        bool hk_staged = (dl.hunk_index >= 0 && dl.hunk_index < static_cast<int>(f.hunks.size()))
                                         && f.hunks[static_cast<size_t>(dl.hunk_index)].staged;
                        std::string ll = hk_staged ? "- Unstage Line" : "+ Stage Line";
                        int lbw = term::Canvas::utf8_cols(ll) + 2;
                        term::Rect lbr{stage_rect_.right() - 2 - lbw, y, lbw, 1};
                        canvas_.fill_rect(lbr, hk_staged ? theme_->yellow : theme_->accent);
                        canvas_.draw_text(lbr.x + 1, y, ll, theme_->accent_fg, term::StyleBold);
                        click_targets_.push_back({lbr, [this, i] {
                            focus_diff_ = true;
                            selected_diff_line_ = i;
                            stage_diff_line(i);
                        }});
                    }
                }
            }
            ++y;
        }

        canvas_.reset_clip();
    }

    // ─────────────────── 3-Way Merge Conflict Resolver View ───────────────────

    void render_conflict_stage() {
        canvas_.set_clip(stage_rect_);
        const int x0 = stage_rect_.x + 2;
        const int content_w = std::max(10, stage_rect_.w - 4);
        const auto& f = repo_.files[static_cast<size_t>(selected_file_)];
        const auto& doc = f.conflict;
        const diff::Language lang = diff::detect_language(f.path);

        // Header bar
        int hy = stage_rect_.y + 1;
        int end_x = canvas_.draw_text(x0, hy, "! CONFLICT RESOLVER  ", theme_->red, term::StyleBold);
        canvas_.draw_text_clipped(end_x, hy, std::max(8, content_w - 46), f.path, theme_->text_primary, term::StyleBold);

        bool ready = doc.all_resolved();
        std::string res_lbl = ready ? "✓ Save & Mark Resolved (Enter)"
                                    : (std::to_string(doc.unresolved_count()) + " unresolved");
        int rbw = term::Canvas::utf8_cols(res_lbl) + 2;
        term::Rect rbr{stage_rect_.right() - 2 - rbw, hy, rbw, 1};
        canvas_.fill_rect(rbr, ready ? theme_->green : theme_->bg_elevated);
        if (ready && modal_ == Modal::None && rbr.contains(mouse_x_, mouse_y_)) canvas_.fill_rect(rbr, theme_->hover_tint);
        canvas_.draw_text(rbr.x + 1, hy, res_lbl, ready ? theme_->accent_fg : theme_->yellow, term::StyleBold);
        click_targets_.push_back({rbr, [this] { resolve_selected_conflict_file(); }});

        canvas_.draw_hline(x0, hy + 1, content_w, theme_->divider);

        if (doc.whole_file()) {
            render_whole_file_conflict(x0, hy + 3, content_w, doc);
            canvas_.reset_clip();
            return;
        }

        // Render conflict blocks & surrounding context
        int y = hy + 2 - diff_scroll_;
        const int min_y = hy + 2;
        const int bottom_y = stage_rect_.bottom();

        for (const auto& seg : doc.segments) {
            if (!seg.is_conflict) {
                for (const auto& line : seg.plain_lines) {
                    if (y >= min_y && y < bottom_y) {
                        git::DiffLine dl{git::DiffLine::Kind::Context, 0, 0, -1, -1, line, {}};
                        draw_highlighted_code_line(x0 + 2, y, content_w - 2, dl, lang);
                    }
                    ++y;
                }
            } else {
                int bi = seg.block_index;
                const auto& b = doc.blocks[static_cast<size_t>(bi)];
                bool active = (bi == active_conflict_block_);

                // Conflict block action header bar
                if (y >= min_y && y < bottom_y) {
                    term::Rect bar{stage_rect_.x + 1, y, stage_rect_.w - 2, 1};
                    canvas_.fill_rect(bar, active ? theme_->bg_selected : theme_->bg_elevated);
                    std::string title = "◆ Conflict #" + std::to_string(bi + 1);
                    if (b.choice != git::ConflictChoice::Unresolved) {
                        title += (b.choice == git::ConflictChoice::Ours) ? "  [✓ OURS]"
                               : (b.choice == git::ConflictChoice::Theirs) ? "  [✓ THEIRS]" : "  [✓ BOTH]";
                    }
                    canvas_.draw_text(x0, y, title, b.choice == git::ConflictChoice::Unresolved ? theme_->yellow : theme_->green,
                                      term::StyleBold);

                    // Inline action buttons: [ 1: Ours ] [ 2: Theirs ] [ 3: Both ]
                    int bx = stage_rect_.right() - 2;
                    auto choice_btn = [&](std::string_view lbl, git::ConflictChoice ch, Rgba active_col) {
                        int w_btn = term::Canvas::utf8_cols(lbl) + 2;
                        term::Rect r{bx - w_btn, y, w_btn, 1};
                        bool chosen = (b.choice == ch);
                        canvas_.fill_rect(r, chosen ? active_col : theme_->bg_bar);
                        if (!chosen && modal_ == Modal::None && r.contains(mouse_x_, mouse_y_))
                            canvas_.fill_rect(r, theme_->hover_tint);
                        canvas_.draw_text(r.x + 1, y, lbl, chosen ? theme_->accent_fg : theme_->text_primary,
                                          chosen ? term::StyleBold : term::StyleNone);
                        click_targets_.push_back({r, [this, bi, ch] {
                            active_conflict_block_ = bi;
                            set_conflict_choice(bi, ch);
                        }});
                        bx = r.x - 1;
                    };

                    choice_btn("3: Both", git::ConflictChoice::Both, theme_->green);
                    choice_btn("2: Theirs", git::ConflictChoice::Theirs, theme_->purple);
                    choice_btn("1: Ours", git::ConflictChoice::Ours, theme_->cyan);
                }
                ++y;

                // OURS section
                if (y >= min_y && y < bottom_y) {
                    canvas_.fill_rect({stage_rect_.x + 1, y, stage_rect_.w - 2, 1}, theme_->cyan.with_alpha(28));
                    canvas_.draw_glyph(x0, y, "▎", theme_->cyan);
                    canvas_.draw_text(x0 + 2, y, "OURS  (" + b.ours_label + ")", theme_->cyan, term::StyleBold);
                }
                ++y;
                for (const auto& l : b.ours_lines) {
                    if (y >= min_y && y < bottom_y) {
                        canvas_.fill_rect({stage_rect_.x + 1, y, stage_rect_.w - 2, 1}, theme_->cyan.with_alpha(14));
                        canvas_.draw_glyph(x0, y, "▎", theme_->cyan);
                        git::DiffLine dl{git::DiffLine::Kind::Context, 0, 0, -1, -1, l, {}};
                        draw_highlighted_code_line(x0 + 2, y, content_w - 2, dl, lang);
                    }
                    ++y;
                }

                // Optional BASE section (diff3)
                if (!b.base_lines.empty()) {
                    if (y >= min_y && y < bottom_y) {
                        canvas_.draw_glyph(x0, y, "▎", theme_->text_muted);
                        canvas_.draw_text(x0 + 2, y, "BASE  (Common Ancestor)", theme_->text_muted, term::StyleItalic);
                    }
                    ++y;
                    for (const auto& l : b.base_lines) {
                        if (y >= min_y && y < bottom_y) {
                            canvas_.draw_glyph(x0, y, "▎", theme_->text_muted);
                            canvas_.draw_text_clipped(x0 + 2, y, content_w - 2, l, theme_->text_muted);
                        }
                        ++y;
                    }
                }

                // THEIRS section
                if (y >= min_y && y < bottom_y) {
                    canvas_.fill_rect({stage_rect_.x + 1, y, stage_rect_.w - 2, 1}, theme_->purple.with_alpha(28));
                    canvas_.draw_glyph(x0, y, "▎", theme_->purple);
                    canvas_.draw_text(x0 + 2, y, "THEIRS  (" + b.theirs_label + ")", theme_->purple, term::StyleBold);
                }
                ++y;
                for (const auto& l : b.theirs_lines) {
                    if (y >= min_y && y < bottom_y) {
                        canvas_.fill_rect({stage_rect_.x + 1, y, stage_rect_.w - 2, 1}, theme_->purple.with_alpha(14));
                        canvas_.draw_glyph(x0, y, "▎", theme_->purple);
                        git::DiffLine dl{git::DiffLine::Kind::Context, 0, 0, -1, -1, l, {}};
                        draw_highlighted_code_line(x0 + 2, y, content_w - 2, dl, lang);
                    }
                    ++y;
                }
                ++y;
            }
        }

        canvas_.reset_clip();
    }

    // No markers to choose between: one side deleted the file, or it is binary or edited
    void render_whole_file_conflict(int x, int y, int w, const git::ConflictDocument& doc) {
        std::string why = !doc.ours_exists && !doc.theirs_exists ? "Both sides removed or renamed this file."
                        : !doc.ours_exists   ? "We deleted this file; they changed it."
                        : !doc.theirs_exists ? "They deleted this file; we changed it."
                        : "This file has no complete conflict markers (binary, or already edited).";
        canvas_.draw_text_clipped(x, y, w, why, theme_->text_primary);
        y += 2;
        const std::pair<const char*, git::ConflictChoice> options[] = {
            {"1", git::ConflictChoice::Ours}, {"2", git::ConflictChoice::Theirs}, {"3", git::ConflictChoice::Both}};
        for (const auto& [key, choice] : options) {
            bool chosen = doc.whole_choice == choice;
            std::string label = std::string(key) + ": " + whole_choice_label(doc, choice);
            term::Rect r = canvas_.draw_pill(x, y, label, chosen ? theme_->accent_fg : theme_->text_primary,
                                             chosen ? theme_->green : theme_->bg_elevated);
            if (!chosen && modal_ == Modal::None && r.contains(mouse_x_, mouse_y_)) canvas_.fill_rect(r, theme_->hover_tint);
            click_targets_.push_back({r, [this, choice = choice] { set_conflict_choice(0, choice); }});
            y += 2;
        }
    }

    void render_history_stage() {
        canvas_.set_clip(stage_rect_);
        const int x0 = stage_rect_.x + 3;
        const int content_w = std::max(10, stage_rect_.w - 6);

        if (repo_.commits.empty()) {
            canvas_.draw_text(x0, stage_rect_.y + 2, "No commits found.", theme_->text_muted);
            canvas_.reset_clip();
            return;
        }

        const auto& c = repo_.commits[static_cast<size_t>(selected_commit_)];
        int y = stage_rect_.y + 2;

        term::Rect card{x0 - 1, y - 1, content_w + 2, 5};
        canvas_.fill_rect(card, theme_->bg_elevated);
        for (int dy = 0; dy < 3; ++dy) canvas_.draw_glyph(card.x, y + dy, "▎", theme_->purple);

        int hx = canvas_.draw_pill(x0 + 1, y, c.hash, theme_->accent_fg, theme_->accent, term::StyleBold).right() + 2;
        if (!c.refs.empty()) canvas_.draw_pill(hx, y, c.refs, theme_->green, theme_->bg_selected);
        canvas_.draw_text_clipped(x0 + 1, y + 1, content_w - 2, c.subject, theme_->text_primary, term::StyleBold);
        canvas_.draw_text(x0 + 1, y + 2, "Author: " + c.author + "   •   " + c.when, theme_->text_secondary);

        y += 5;

        if (repo_.is_live_git) {
            if (active_commit_diff_.hash != c.full_hash) {
                canvas_.draw_text(x0, y + 1, "Loading commit patch…", theme_->text_muted, term::StyleItalic);
            } else {
                canvas_.draw_text(x0, y, "COMMIT PATCH", theme_->text_muted, term::StyleBold);
                y += 1;
                canvas_.draw_hline(x0, y++, content_w, theme_->divider);

                for (int i = diff_scroll_; i < static_cast<int>(active_commit_diff_.lines.size()) && y < stage_rect_.bottom(); ++i) {
                    const auto& dl = active_commit_diff_.lines[static_cast<size_t>(i)];
                    term::Rect line_r{stage_rect_.x + 2, y, stage_rect_.w - 4, 1};
                    if (dl.kind == git::DiffLine::Kind::FileHeader) {
                        canvas_.fill_rect(line_r, theme_->bg_selected);
                        canvas_.draw_text_clipped(x0, y, content_w, dl.text, theme_->text_primary, term::StyleBold);
                    } else if (dl.kind == git::DiffLine::Kind::Info) {
                        canvas_.draw_text_clipped(x0, y, content_w, dl.text, theme_->text_muted, term::StyleItalic);
                    } else if (dl.kind == git::DiffLine::Kind::HunkHeader) {
                        canvas_.fill_rect(line_r, theme_->diff_hunk_bg);
                        canvas_.draw_text_clipped(x0, y, content_w, dl.text, theme_->purple, term::StyleItalic);
                    } else {
                        Rgba bg = (dl.kind == git::DiffLine::Kind::Add) ? theme_->diff_add_bg
                                : (dl.kind == git::DiffLine::Kind::Del) ? theme_->diff_del_bg
                                : theme_->bg_canvas;
                        if (bg != theme_->bg_canvas) canvas_.fill_rect(line_r, bg);
                        std::string_view sign = (dl.kind == git::DiffLine::Kind::Add) ? "+ "
                                              : (dl.kind == git::DiffLine::Kind::Del) ? "- " : "  ";
                        Rgba sfg = (dl.kind == git::DiffLine::Kind::Add) ? theme_->green
                                 : (dl.kind == git::DiffLine::Kind::Del) ? theme_->red : theme_->text_muted;
                        canvas_.draw_text(x0, y, sign, sfg);
                        draw_highlighted_code_line(x0 + 2, y, std::max(1, content_w - 2), dl);
                    }
                    ++y;
                }
            }
        } else {
            y += 1;
            canvas_.draw_text(x0, y, "COMMIT NOTES", theme_->text_muted, term::StyleBold);
            y += 2;
            for (const auto& line : c.summary_lines) {
                canvas_.draw_text_clipped(x0, y++, content_w, "• " + line, theme_->text_primary);
            }
        }

        canvas_.reset_clip();
    }

    void render_bottom_bar(int w, int h) {
        int y = h - 1;
        canvas_.fill_rect({0, y, w, 1}, theme_->bg_bar);

        std::string mode = repo_.is_live_git ? ("● LIVE  " + repo_.repo_name) : "○ DEMO MODE";
        int mode_w = std::min(w / 3, term::Canvas::utf8_cols(mode));
        int mx = w - mode_w - 2;
        if (mx > 4) {
            canvas_.draw_text_clipped(mx, y, mode_w, mode,
                                      repo_.is_live_git ? theme_->green : theme_->yellow);
        }

        int x = 2;
        int limit_x = std::max(2, mx - 2);
        auto hint = [&](std::string_view key, std::string_view desc) {
            int need = term::Canvas::utf8_cols(key) + term::Canvas::utf8_cols(desc) + 4;
            if (x + need > limit_x) return;
            x = canvas_.draw_text(x, y, key, theme_->accent, term::StyleBold) + 1;
            x = canvas_.draw_text(x, y, desc, theme_->text_secondary) + 3;
        };

        if (focus_diff_) {
            hint("↑↓/jk", "Select Line");
            hint("s/Space", "Stage Line");
            hint("Esc", "Back to Files");
        } else if (viewing_conflict_file()) {
            hint("1", "Ours");
            hint("2", "Theirs");
            hint("3", "Both");
            if (!current_file().conflict.whole_file()) hint("n/N", "Next/Prev");
            hint("Enter", "Save & Resolve");
        } else {
            hint("Enter", "Lines");
            hint("s", "Stage");
            hint("c", "Commit");
            hint("i", "Rebase");
            hint("P/p", "Push/Pull");
            hint("b", "Branch");
            hint("Ctrl+P", "Palette");
        }
    }

    // ─────────────────── Floating Alpha-Dimmed Modals ───────────────────

    term::Rect draw_modal_shell(int w, int h, int mw, int mh, float t) {
        Rgba scrim = theme_->scrim.with_alpha(static_cast<uint8_t>(theme_->scrim.a * t));
        canvas_.fill_rect({0, 0, w, h}, scrim);

        int mx = (w - mw) / 2;
        int my = std::max(2, (h - mh) / 3) - static_cast<int>((1.0f - t) * 2.0f);
        term::Rect modal{mx, my, mw, mh};
        canvas_.draw_shadow(modal, static_cast<uint8_t>(120 * t));
        canvas_.fill_rect(modal, theme_->bg_modal);
        canvas_.draw_rounded_border(modal, theme_->divider_active);
        click_targets_.push_back({modal, [] {}});
        return modal;
    }

    // Visual Interactive Rebase Studio with Live Resulting Stack Preview!
    void render_rebase_modal(int w, int h) {
        float t = modal_anim_.value();
        int mw = std::min({96, w - 2, std::max(56, w - 6)});
        int rows = std::max(4, static_cast<int>(rebase_plan_.entries.size()));
        int mh = std::min(h - 4, rows + 7);
        term::Rect modal = draw_modal_shell(w, h, mw, mh, t);

        canvas_.draw_text(modal.x + 2, modal.y + 1, "◆ VISUAL INTERACTIVE REBASE", theme_->purple, term::StyleBold);
        std::string onto_lbl = rebase_plan_.onto_root ? "onto --root" : ("onto " + rebase_plan_.onto_base.substr(0, 7));
        canvas_.draw_pill(modal.right() - term::Canvas::utf8_cols(onto_lbl) - 4, modal.y + 1,
                          onto_lbl, theme_->cyan, theme_->bg_elevated);
        canvas_.draw_hline(modal.x + 1, modal.y + 2, mw - 2, theme_->divider);

        int split_x = modal.x + (mw * 58) / 100;
        int body_y = modal.y + 3;
        int body_h = modal.bottom() - body_y - 2;
        canvas_.draw_vline(split_x, body_y, body_h, theme_->divider);

        // Left pane: Editable Rebase Todo (Oldest -> Newest)
        canvas_.draw_text(modal.x + 2, body_y, "PLAN (OLDEST → NEWEST)", theme_->text_muted, term::StyleBold);
        int ry = body_y + 1;
        int left_w = split_x - modal.x - 2;

        const int plan_n = static_cast<int>(rebase_plan_.entries.size());
        for (int i = first_visible(rebase_selected_, plan_n, modal.bottom() - 3 - ry);
             i < plan_n && ry < modal.bottom() - 3; ++i) {
            const auto& e = rebase_plan_.entries[static_cast<size_t>(i)];
            term::Rect row{modal.x + 1, ry, left_w, 1};
            bool sel = (i == rebase_selected_);
            if (sel) {
                canvas_.fill_rect(row, theme_->bg_selected);
                canvas_.draw_glyph(row.x, ry, "▎", theme_->purple);
            }

            Rgba act_bg = (e.action == git::RebaseAction::Pick)   ? theme_->accent
                        : (e.action == git::RebaseAction::Squash) ? theme_->purple
                        : (e.action == git::RebaseAction::Fixup)  ? theme_->yellow
                        : theme_->red;
            std::string act_lbl = git::rebase_action_cmd(e.action);
            while (act_lbl.size() < 6) act_lbl.push_back(' ');

            term::Rect act_r = canvas_.draw_pill(modal.x + 2, ry, act_lbl, theme_->accent_fg, act_bg, term::StyleBold);
            click_targets_.push_back({act_r, [this, i] {
                rebase_selected_ = i;
                auto& a = rebase_plan_.entries[static_cast<size_t>(i)].action;
                a = git::next_rebase_action(a);
            }});

            int hx = canvas_.draw_text(act_r.right() + 1, ry, e.hash, theme_->cyan) + 1;
            int subj_w = std::max(4, split_x - hx - 7);
            Rgba subj_fg = (e.action == git::RebaseAction::Drop) ? theme_->text_muted
                         : (sel ? theme_->text_primary : theme_->text_secondary);
            canvas_.draw_text_clipped(hx, ry, subj_w, e.subject, subj_fg);

            // Reorder up/down buttons
            term::Rect up_r{split_x - 6, ry, 2, 1};
            term::Rect dn_r{split_x - 3, ry, 2, 1};
            canvas_.draw_text(up_r.x, ry, "↑", i > 0 ? theme_->text_secondary : theme_->divider);
            canvas_.draw_text(dn_r.x, ry, "↓", i + 1 < static_cast<int>(rebase_plan_.entries.size()) ? theme_->text_secondary : theme_->divider);
            click_targets_.push_back({up_r, [this, i] {
                if (i > 0) {
                    std::swap(rebase_plan_.entries[static_cast<size_t>(i)], rebase_plan_.entries[static_cast<size_t>(i - 1)]);
                    rebase_selected_ = i - 1;
                }
            }});
            click_targets_.push_back({dn_r, [this, i] {
                if (i + 1 < static_cast<int>(rebase_plan_.entries.size())) {
                    std::swap(rebase_plan_.entries[static_cast<size_t>(i)], rebase_plan_.entries[static_cast<size_t>(i + 1)]);
                    rebase_selected_ = i + 1;
                }
            }});
            ++ry;
        }

        // Right pane: Live Resulting Commit DAG Preview (Newest on top!)
        int px = split_x + 2;
        int right_w = modal.right() - px - 2;
        canvas_.draw_text(px, body_y, "LIVE RESULT PREVIEW", theme_->green, term::StyleBold);
        auto preview = rebase_plan_.preview();
        int py = body_y + 1;
        if (preview.empty()) {
            canvas_.draw_text(px, py, "(all commits dropped)", theme_->red, term::StyleItalic);
        } else {
            for (size_t i = 0; i < preview.size() && py < modal.bottom() - 3; ++i) {
                const auto& pc = preview[i];
                canvas_.draw_glyph(px, py, "●", pc.modified ? theme_->purple : theme_->green);
                std::string lbl = pc.label;
                if (pc.squashed_count > 0) lbl += " (+" + std::to_string(pc.squashed_count) + ")";
                canvas_.draw_text_clipped(px + 2, py, std::max(4, right_w - 2), lbl,
                                          pc.modified ? theme_->text_primary : theme_->text_secondary,
                                          pc.modified ? term::StyleBold : term::StyleNone);
                ++py;
            }
        }

        // Footer bar
        int fy = modal.bottom() - 2;
        canvas_.draw_hline(modal.x + 1, fy - 1, mw - 2, theme_->divider);
        canvas_.draw_text_clipped(modal.x + 2, fy, mw - 24,
                                  "p/s/f/d Action   •   K/J Reorder   •   Enter Execute   •   Esc Cancel",
                                  theme_->text_muted);

        std::string go_lbl = "▶ Execute Rebase";
        int gbw = term::Canvas::utf8_cols(go_lbl) + 2;
        term::Rect go_r{modal.right() - 2 - gbw, fy, gbw, 1};
        canvas_.fill_rect(go_r, theme_->green);
        if (go_r.contains(mouse_x_, mouse_y_)) canvas_.fill_rect(go_r, theme_->hover_tint);
        canvas_.draw_text(go_r.x + 1, fy, go_lbl, theme_->accent_fg, term::StyleBold);
        click_targets_.push_back({go_r, [this] { execute_rebase_plan(); }});
    }

    // First row to draw so that the selected one is on screen
    static int first_visible(int selected, int count, int rows) {
        return std::clamp(selected - rows + 1, 0, std::max(0, count - std::max(1, rows)));
    }

    void render_command_palette(int w, int h) {
        float t = modal_anim_.value();
        auto matches = filtered_command_indices();
        int mw = std::min(68, std::max(36, w - 8));
        int mh = std::min(h - 6, 5 + std::max(1, static_cast<int>(matches.size())));
        term::Rect modal = draw_modal_shell(w, h, mw, mh, t);

        canvas_.draw_text(modal.x + 2, modal.y + 1, "❯", theme_->accent, term::StyleBold);
        if (palette_query_.empty()) {
            canvas_.draw_text(modal.x + 4, modal.y + 1, "Type a command…", theme_->text_muted, term::StyleItalic);
        } else {
            canvas_.draw_input(modal.x + 4, modal.y + 1, mw - 7, palette_query_, true, theme_->text_primary);
        }
        canvas_.draw_hline(modal.x + 1, modal.y + 2, mw - 2, theme_->divider);

        int ry = modal.y + 3;
        if (matches.empty()) {
            canvas_.draw_text(modal.x + 3, ry, "No matching commands", theme_->text_muted);
            return;
        }

        palette_selected_ = std::clamp(palette_selected_, 0, static_cast<int>(matches.size()) - 1);
        const int count = static_cast<int>(matches.size());
        const int first = first_visible(palette_selected_, count, modal.bottom() - 1 - ry);
        // Hovering selects a row, but only when the mouse moved: a resting pointer must not
        // fight with the arrow keys
        if (mouse_moved_ && mouse_x_ > modal.x && mouse_x_ < modal.right() - 1 &&
            mouse_y_ >= ry && mouse_y_ < modal.bottom() - 1 && first + mouse_y_ - ry < count)
            palette_selected_ = first + mouse_y_ - ry;
        for (int i = first; i < count && ry < modal.bottom() - 1; ++i) {
            int cmd_idx = matches[static_cast<size_t>(i)];
            const auto& cmd = commands_[static_cast<size_t>(cmd_idx)];
            term::Rect row{modal.x + 1, ry, mw - 2, 1};
            bool sel = (i == palette_selected_);

            if (sel) {
                canvas_.fill_rect(row, theme_->bg_selected);
                canvas_.draw_glyph(row.x, ry, "▎", theme_->accent);
            }
            canvas_.draw_text_clipped(modal.x + 3, ry, mw - 18, cmd.title,
                                      sel ? theme_->text_primary : theme_->text_secondary,
                                      sel ? term::StyleBold : term::StyleNone);
            int sx = modal.right() - 2 - term::Canvas::utf8_cols(cmd.shortcut) - 2;
            if (sx > modal.x + 10) canvas_.draw_pill(sx, ry, cmd.shortcut, theme_->accent, theme_->bg_elevated);
            click_targets_.push_back({row, [this, cmd_idx] {
                close_modal();
                commands_[static_cast<size_t>(cmd_idx)].action();
            }});
            ++ry;
        }
    }

    void render_commit_modal(int w, int h) {
        float t = modal_anim_.value();
        int mw = std::min({68, w - 2, std::max(40, w - 8)});
        int mh = 11;
        term::Rect modal = draw_modal_shell(w, h, mw, mh, t);

        int staged_cnt = count_staged_files();
        canvas_.draw_text(modal.x + 2, modal.y + 1, "COMMIT CHANGES", theme_->accent, term::StyleBold);
        std::string badge = std::to_string(staged_cnt) + (staged_cnt == 1 ? " file staged" : " files staged");
        canvas_.draw_pill(modal.right() - term::Canvas::utf8_cols(badge) - 4, modal.y + 1,
                          badge, staged_cnt > 0 ? theme_->green : theme_->yellow, theme_->bg_elevated);
        canvas_.draw_hline(modal.x + 1, modal.y + 2, mw - 2, theme_->divider);

        int slen = term::Canvas::utf8_cols(commit_subject_);
        Rgba cnt_fg = (slen > 72) ? theme_->red : (slen > 50) ? theme_->yellow : theme_->text_muted;
        canvas_.draw_text(modal.x + 2, modal.y + 3, "Subject", !commit_focus_body_ ? theme_->text_primary : theme_->text_secondary);
        std::string cnt_str = std::to_string(slen) + "/50";
        canvas_.draw_text(modal.right() - 2 - static_cast<int>(cnt_str.size()), modal.y + 3, cnt_str, cnt_fg);

        term::Rect subj_box{modal.x + 2, modal.y + 4, mw - 4, 1};
        canvas_.fill_rect(subj_box, theme_->bg_input);
        if (commit_subject_.empty() && commit_focus_body_) {
            canvas_.draw_text(subj_box.x + 1, subj_box.y, "feat: concise summary…", theme_->text_muted, term::StyleItalic);
        } else {
            canvas_.draw_input(subj_box.x + 1, subj_box.y, subj_box.w - 2, commit_subject_,
                               !commit_focus_body_, theme_->text_primary);
        }
        click_targets_.push_back({subj_box, [this] { commit_focus_body_ = false; }});

        canvas_.draw_text(modal.x + 2, modal.y + 6, "Description (optional)", commit_focus_body_ ? theme_->text_primary : theme_->text_secondary);
        term::Rect body_box{modal.x + 2, modal.y + 7, mw - 4, 1};
        canvas_.fill_rect(body_box, theme_->bg_input);
        if (commit_body_.empty() && !commit_focus_body_) {
            canvas_.draw_text(body_box.x + 1, body_box.y, "Tab to add details…", theme_->text_muted, term::StyleItalic);
        } else {
            canvas_.draw_input(body_box.x + 1, body_box.y, body_box.w - 2, commit_body_,
                               commit_focus_body_, theme_->text_primary);
        }
        click_targets_.push_back({body_box, [this] { commit_focus_body_ = true; }});

        canvas_.draw_text(modal.x + 2, modal.y + 9, "Enter Commit • Tab Field • Esc", theme_->text_muted);

        std::string go_lbl = "✓ Commit";
        int gbw = term::Canvas::utf8_cols(go_lbl) + 2;
        term::Rect go_r{modal.right() - 2 - gbw, modal.y + 9, gbw, 1};
        canvas_.fill_rect(go_r, theme_->green);
        if (go_r.contains(mouse_x_, mouse_y_)) canvas_.fill_rect(go_r, theme_->hover_tint);
        canvas_.draw_text(go_r.x + 1, go_r.y, go_lbl, theme_->accent_fg, term::StyleBold);
        click_targets_.push_back({go_r, [this] { submit_commit(); }});
    }

    void render_branch_modal(int w, int h) {
        float t = modal_anim_.value();
        auto matches = filtered_branch_indices();
        int mw = std::min(58, std::max(34, w - 8));
        int mh = std::min(h - 6, 5 + std::max(1, static_cast<int>(matches.size())));
        term::Rect modal = draw_modal_shell(w, h, mw, mh, t);

        canvas_.draw_text(modal.x + 2, modal.y + 1, "⎇", theme_->cyan, term::StyleBold);
        if (branch_query_.empty()) {
            canvas_.draw_text(modal.x + 4, modal.y + 1, "Switch branch…", theme_->text_muted, term::StyleItalic);
        } else {
            canvas_.draw_input(modal.x + 4, modal.y + 1, mw - 7, branch_query_, true, theme_->text_primary);
        }
        canvas_.draw_hline(modal.x + 1, modal.y + 2, mw - 2, theme_->divider);

        int ry = modal.y + 3;
        if (matches.empty()) {
            canvas_.draw_text(modal.x + 3, ry, "No matching branches", theme_->text_muted);
            return;
        }

        branch_selected_ = std::clamp(branch_selected_, 0, static_cast<int>(matches.size()) - 1);
        const int count = static_cast<int>(matches.size());
        const int first = first_visible(branch_selected_, count, modal.bottom() - 1 - ry);
        // Hovering selects a row, but only when the mouse moved: a resting pointer must not
        // fight with the arrow keys
        if (mouse_moved_ && mouse_x_ > modal.x && mouse_x_ < modal.right() - 1 &&
            mouse_y_ >= ry && mouse_y_ < modal.bottom() - 1 && first + mouse_y_ - ry < count)
            branch_selected_ = first + mouse_y_ - ry;
        for (int i = first; i < count && ry < modal.bottom() - 1; ++i) {
            int bi = matches[static_cast<size_t>(i)];
            const auto& br = repo_.branches[static_cast<size_t>(bi)];
            term::Rect row{modal.x + 1, ry, mw - 2, 1};
            bool sel = (i == branch_selected_);

            if (sel) {
                canvas_.fill_rect(row, theme_->bg_selected);
                canvas_.draw_glyph(row.x, ry, "▎", theme_->accent);
            }
            canvas_.draw_glyph(modal.x + 2, ry, br.is_current ? "●" : "○",
                               br.is_current ? theme_->green : theme_->text_muted);
            canvas_.draw_text_clipped(modal.x + 4, ry, mw - 22, br.name,
                                      sel ? theme_->text_primary : theme_->text_secondary,
                                      (sel || br.is_current) ? term::StyleBold : term::StyleNone);
            if (!br.upstream.empty()) {
                int ux = modal.right() - 2 - term::Canvas::utf8_cols(br.upstream);
                if (ux > modal.x + 18) canvas_.draw_text(ux, ry, br.upstream, theme_->text_muted);
            }
            std::string bname = br.name;
            click_targets_.push_back({row, [this, bname] { switch_branch(bname); }});
            ++ry;
        }
    }

    void render_progress_card(int w, int h) {
        static constexpr std::string_view kSpin[10] = {
            "⠋","⠙","⠹","⠸","⠼","⠴","⠦","⠧","⠇","⠏"
        };
        std::string title = std::string(kSpin[static_cast<size_t>(spinner_frame_)]) + " " + progress_op_ + "…";
        int pw = std::min(56, std::max(28, w - 6));
        int px = w - pw - 2;
        int py = h - 5;
        if (py < 2) return;

        term::Rect r{px, py, pw, 4};
        canvas_.draw_shadow(r, 100);
        canvas_.fill_rect(r, theme_->bg_elevated);
        canvas_.draw_rounded_border(r, theme_->cyan);
        canvas_.draw_text_clipped(px + 2, py + 1, pw - 4, title, theme_->cyan, term::StyleBold);
        canvas_.draw_text_clipped(px + 2, py + 2, pw - 4, progress_line_, theme_->text_secondary);
    }

    void render_toast(int w, int h) {
        float t = toast_anim_.value();
        std::string prefix = toast_is_error_ ? "✕  " : "✓  ";
        std::string text = prefix + toast_text_;
        int tw = std::min(w - 4, term::Canvas::utf8_cols(text) + 4);
        int tx = w - tw - 2 + static_cast<int>((1.0f - t) * 6.0f);
        int ty = h - 4;
        if (ty < 2) return;

        term::Rect r{tx, ty, tw, 3};
        canvas_.draw_shadow(r, static_cast<uint8_t>(95 * t));
        canvas_.fill_rect(r, theme_->bg_elevated);
        canvas_.draw_rounded_border(r, toast_is_error_ ? theme_->red : theme_->green);
        canvas_.draw_text_clipped(tx + 2, ty + 1, tw - 4, text, theme_->text_primary, term::StyleBold);
    }
};

} // namespace ui

#pragma once

#include "git/repo_loader.hpp"
#include "term/terminal.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace git {

struct SnapshotReadyEvent {
    RepoSnapshot snapshot;
    bool notify_user = false;
};

struct CommitDiffReadyEvent {
    CommitDiff diff;
};

struct OpFinishedEvent {
    OpResult result;
    std::string undo_sha;
};

struct ProgressUpdateEvent {
    std::string op_name;
    std::string line;
    bool active = false;
};

using WorkerEvent = std::variant<
    SnapshotReadyEvent,
    CommitDiffReadyEvent,
    OpFinishedEvent,
    ProgressUpdateEvent
>;

class GitWorker {
public:
    explicit GitWorker(term::Terminal& terminal)
        : terminal_(terminal),
          op_worker_([this] { run_op_loop(); }),
          diff_worker_([this] { run_diff_loop(); }) {}

    ~GitWorker() {
        {
            std::lock_guard lk1(job_mu_);
            std::lock_guard lk2(diff_mu_);
            stopping_ = true;
        }
        job_cv_.notify_all();
        diff_cv_.notify_all();
        if (op_worker_.joinable()) op_worker_.join();
        if (diff_worker_.joinable()) diff_worker_.join();
    }

    GitWorker(const GitWorker&) = delete;
    GitWorker& operator=(const GitWorker&) = delete;

    bool busy() const { return active_jobs_.load() > 0; }

    void request_refresh(std::string dir, bool notify_user = false) {
        if (!notify_user && refresh_queued_.exchange(true)) return;
        enqueue([this, d = std::move(dir), notify_user] {
            refresh_queued_.store(false);
            auto snap = RepoLoader::load(d);
            push_event(SnapshotReadyEvent{std::move(snap), notify_user});
        });
    }

    void request_op_and_refresh(std::string dir, std::function<OpResult()> op) {
        enqueue([this, d = std::move(dir), fn = std::move(op)] {
            OpResult res = fn();
            push_event(OpFinishedEvent{std::move(res), ""});
            auto snap = RepoLoader::load(d);
            push_event(SnapshotReadyEvent{std::move(snap), false});
        });
    }

    void request_discard_and_refresh(std::string dir, std::string path, char status) {
        enqueue([this, d = std::move(dir), p = std::move(path), status] {
            auto [res, sha] = RepoLoader::discard_file_safe(d, p, status);
            push_event(OpFinishedEvent{std::move(res), std::move(sha)});
            auto snap = RepoLoader::load(d);
            push_event(SnapshotReadyEvent{std::move(snap), false});
        });
    }

    // Async Push / Pull / Fetch with live streaming progress updates to the UI thread
    void request_remote_op(std::string dir, std::string root,
                           std::string op_name, std::string git_args) {
        enqueue([this, d = std::move(dir), r = std::move(root),
                 name = std::move(op_name), args = std::move(git_args)] {
            push_event(ProgressUpdateEvent{name, "Connecting to remote…", true});
            OpResult res = RepoLoader::run_remote_streaming(
                r, args, name,
                [this, &name](const std::string& line) {
                    push_event(ProgressUpdateEvent{name, line, true});
                }
            );
            push_event(ProgressUpdateEvent{name, "", false});
            push_event(OpFinishedEvent{std::move(res), ""});
            auto snap = RepoLoader::load(d);
            push_event(SnapshotReadyEvent{std::move(snap), false});
        });
    }

    void request_commit_diff(std::string root, std::string hash) {
        {
            std::lock_guard lk(diff_mu_);
            ++diff_gen_;
            pending_diff_ = DiffReq{diff_gen_, std::move(root), std::move(hash)};
        }
        diff_cv_.notify_one();
    }

    std::vector<WorkerEvent> drain_events() {
        std::lock_guard lk(ev_mu_);
        std::vector<WorkerEvent> out;
        out.swap(events_);
        return out;
    }

private:
    struct DiffReq {
        uint64_t gen = 0;
        std::string root;
        std::string hash;
    };

    term::Terminal& terminal_;

    std::mutex job_mu_;
    std::condition_variable job_cv_;
    std::deque<std::function<void()>> jobs_;
    bool stopping_ = false;
    std::atomic<int> active_jobs_{0};
    std::atomic<bool> refresh_queued_{false};

    std::mutex diff_mu_;
    std::condition_variable diff_cv_;
    uint64_t diff_gen_ = 0;
    std::optional<DiffReq> pending_diff_;

    std::mutex ev_mu_;
    std::vector<WorkerEvent> events_;

    std::thread op_worker_;
    std::thread diff_worker_;

    void enqueue(std::function<void()> fn) {
        {
            std::lock_guard lk(job_mu_);
            jobs_.push_back(std::move(fn));
            active_jobs_.fetch_add(1);
        }
        job_cv_.notify_one();
    }

    void push_event(WorkerEvent ev) {
        {
            std::lock_guard lk(ev_mu_);
            events_.push_back(std::move(ev));
        }
        terminal_.wakeup();
    }

    void run_op_loop() {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock lk(job_mu_);
                job_cv_.wait(lk, [this] { return stopping_ || !jobs_.empty(); });
                if (stopping_) break;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            if (job) {
                job();
                active_jobs_.fetch_sub(1);
            }
        }
    }

    void run_diff_loop() {
        while (true) {
            DiffReq req{};
            {
                std::unique_lock lk(diff_mu_);
                diff_cv_.wait(lk, [this] { return stopping_ || pending_diff_.has_value(); });
                if (stopping_) break;
                req = std::move(*pending_diff_);
                pending_diff_.reset();
            }
            active_jobs_.fetch_add(1);
            CommitDiff cd = RepoLoader::load_commit_diff(req.root, req.hash);
            active_jobs_.fetch_sub(1);

            bool still_latest = false;
            {
                std::lock_guard lk(diff_mu_);
                still_latest = (req.gen == diff_gen_);
            }
            if (still_latest) {
                push_event(CommitDiffReadyEvent{std::move(cd)});
            }
        }
    }
};

} // namespace git

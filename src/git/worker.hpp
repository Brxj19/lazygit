#pragma once

#include "git/repo_loader.hpp"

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

enum class OpKind { Generic, Commit, Discard, Undo, Transfer };

struct OpOutcome {
    OpResult result;
    std::optional<DiscardRecord> discarded = {};
};

struct SnapshotReadyEvent { RepoSnapshot snapshot; bool notify_user = false; };
struct CommitDiffReadyEvent { CommitDiff diff; };
struct OpFinishedEvent { OpOutcome outcome; OpKind kind = OpKind::Generic; };
struct OpSettledEvent {}; // The operation is done and its new snapshot was delivered
struct ProgressUpdateEvent { std::string op_name; std::string line; bool active = false; };

using WorkerEvent = std::variant<SnapshotReadyEvent, CommitDiffReadyEvent, OpFinishedEvent,
                                 OpSettledEvent, ProgressUpdateEvent>;

// Runs git in the background. Operations on the working tree or index run one at a time;
// push and fetch have their own thread, so staging keeps working during a long transfer.
class GitWorker {
public:
    // `wake` is called from background threads when events are ready
    explicit GitWorker(std::function<void()> wake) : wake_(std::move(wake)) {}

    // Stops whatever is still running
    ~GitWorker() {
        op_cancel_.cancel();
        remote_cancel_.cancel();
        diff_cancel_.cancel();
        diffs_.stop();
        remotes_.stop();
        ops_.stop();
    }

    GitWorker(const GitWorker&) = delete;
    GitWorker& operator=(const GitWorker&) = delete;

    bool busy() const { return active_jobs_.load() > 0; }

    void request_refresh(std::string dir, bool notify_user = false) {
        if (!notify_user && refresh_queued_.exchange(true)) return;
        enqueue(ops_, [this, d = std::move(dir), notify_user] {
            if (!notify_user) refresh_queued_.store(false);
            refresh(d, notify_user);
        });
    }

    void request_op(std::string dir, OpKind kind, std::function<OpOutcome(CancelToken*)> op) {
        enqueue(ops_, [this, d = std::move(dir), kind, fn = std::move(op)] {
            push_event(OpFinishedEvent{fn(&op_cancel_), kind});
            refresh(d, false);
            push_event(OpSettledEvent{});
        });
    }

    // Pull changes the working tree, so it takes its turn with the other operations and
    // ends with an OpSettledEvent. Push and fetch do not.
    void request_remote_op(std::string root, RemoteOp op, std::string label) {
        const bool pull = op == RemoteOp::Pull;
        enqueue(pull ? ops_ : remotes_, [this, root = std::move(root), op, label = std::move(label), pull] {
            push_event(ProgressUpdateEvent{label, "Connecting to remote…", true});
            OpResult res = RepoLoader::run_remote(
                root, op,
                [&](const std::string& line) { push_event(ProgressUpdateEvent{label, line, true}); },
                pull ? &op_cancel_ : &remote_cancel_);
            push_event(ProgressUpdateEvent{label, "", false});
            push_event(OpFinishedEvent{{std::move(res)}, pull ? OpKind::Generic : OpKind::Transfer});
            if (pull) {
                refresh(root, false);
                push_event(OpSettledEvent{});
            } else {
                request_refresh(root);
            }
        });
    }

    void request_commit_diff(std::string root, std::string hash) {
        uint64_t gen = ++diff_gen_;
        enqueue(diffs_, [this, gen, r = std::move(root), h = std::move(hash)] {
            if (gen != diff_gen_.load()) return; // A newer selection replaced this one
            CommitDiff cd = RepoLoader::load_commit_diff(r, h, &diff_cancel_);
            if (gen == diff_gen_.load()) push_event(CommitDiffReadyEvent{std::move(cd)});
        });
    }

    void forget_commit_diff() { ++diff_gen_; }

    std::vector<WorkerEvent> drain_events() {
        std::lock_guard lk(ev_mu_);
        std::vector<WorkerEvent> out;
        out.swap(events_);
        return out;
    }

private:
    class Lane {
    public:
        Lane() : thread_([this] { loop(); }) {}
        ~Lane() { stop(); }

        void add(std::function<void()> fn) {
            {
                std::lock_guard lk(mu_);
                if (stopping_) return;
                jobs_.push_back(std::move(fn));
            }
            cv_.notify_one();
        }
        void stop() {
            {
                std::lock_guard lk(mu_);
                stopping_ = true;
            }
            cv_.notify_all();
            if (thread_.joinable()) thread_.join();
        }

    private:
        std::mutex mu_;
        std::condition_variable cv_;
        std::deque<std::function<void()>> jobs_;
        bool stopping_ = false;
        std::thread thread_; // Last: it uses everything above

        void loop() {
            while (true) {
                std::function<void()> job;
                {
                    std::unique_lock lk(mu_);
                    cv_.wait(lk, [this] { return stopping_ || !jobs_.empty(); });
                    if (stopping_) return;
                    job = std::move(jobs_.front());
                    jobs_.pop_front();
                }
                job();
            }
        }
    };

    std::function<void()> wake_;
    std::atomic<int> active_jobs_{0};
    std::atomic<bool> refresh_queued_{false};
    std::atomic<uint64_t> diff_gen_{0};
    CancelToken op_cancel_, remote_cancel_, diff_cancel_;

    std::mutex ev_mu_;
    std::vector<WorkerEvent> events_;

    Lane ops_, remotes_, diffs_; // Last: their threads use everything above

    void enqueue(Lane& lane, std::function<void()> fn) {
        active_jobs_.fetch_add(1);
        lane.add([this, fn = std::move(fn)] {
            fn();
            active_jobs_.fetch_sub(1);
        });
    }

    void refresh(const std::string& dir, bool notify) {
        push_event(SnapshotReadyEvent{RepoLoader::load(dir, &op_cancel_), notify});
    }

    void push_event(WorkerEvent ev) {
        {
            std::lock_guard lk(ev_mu_);
            events_.push_back(std::move(ev));
        }
        wake_();
    }
};

} // namespace git

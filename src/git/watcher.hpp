#pragma once

#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <functional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <sys/event.h>
#endif

namespace git {

// Native macOS kqueue filesystem watcher with 120ms debouncing.
// Watches the repository root and key .git metadata files so external edits,
// commits, or branch switches refresh the TUI automatically without polling.
class RepoWatcher {
public:
    RepoWatcher() = default;

    ~RepoWatcher() { stop(); }

    RepoWatcher(const RepoWatcher&) = delete;
    RepoWatcher& operator=(const RepoWatcher&) = delete;

    void start(const std::string& repo_root, std::function<void()> on_change) {
        stop();
#if defined(__APPLE__)
        if (repo_root.empty()) return;
        stop_requested_.store(false);
        ::pipe(stop_pipe_);
        ::fcntl(stop_pipe_[0], F_SETFL, O_NONBLOCK);
        ::fcntl(stop_pipe_[1], F_SETFL, O_NONBLOCK);

        thread_ = std::thread([this, repo_root, cb = std::move(on_change)]() {
            run_kqueue(repo_root, cb);
        });
#else
        (void)repo_root;
        (void)on_change;
#endif
    }

    void stop() {
#if defined(__APPLE__)
        stop_requested_.store(true);
        if (stop_pipe_[1] >= 0) {
            char b = 1;
            (void)::write(stop_pipe_[1], &b, 1);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (stop_pipe_[0] >= 0) { ::close(stop_pipe_[0]); stop_pipe_[0] = -1; }
        if (stop_pipe_[1] >= 0) { ::close(stop_pipe_[1]); stop_pipe_[1] = -1; }
#endif
    }

private:
#if defined(__APPLE__)
    std::atomic<bool> stop_requested_{false};
    int stop_pipe_[2]{-1, -1};
    std::thread thread_;

    void run_kqueue(const std::string& root, const std::function<void()>& on_change) {
        int kq = ::kqueue();
        if (kq < 0) return;

        std::vector<int> watched_fds;
        auto watch_path = [&](const std::string& path) {
            int fd = ::open(path.c_str(), O_EVTONLY);
            if (fd < 0) return;
            struct kevent ev{};
            EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
                   NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_RENAME | NOTE_DELETE,
                   0, nullptr);
            if (::kevent(kq, &ev, 1, nullptr, 0, nullptr) == 0) {
                watched_fds.push_back(fd);
            } else {
                ::close(fd);
            }
        };

        watch_path(root);
        watch_path(root + "/.git");
        watch_path(root + "/.git/index");
        watch_path(root + "/.git/HEAD");
        watch_path(root + "/.git/refs/heads");

        // Level-triggered read event guarantees stop byte is never missed
        struct kevent stop_ev{};
        EV_SET(&stop_ev, stop_pipe_[0], EVFILT_READ, EV_ADD, 0, 0, nullptr);
        ::kevent(kq, &stop_ev, 1, nullptr, 0, nullptr);

        bool pending_notify = false;
        struct kevent events[8];

        while (!stop_requested_.load()) {
            timespec ts{};
            timespec* timeout = nullptr;
            if (pending_notify) {
                ts.tv_sec = 0;
                ts.tv_nsec = 120 * 1000 * 1000; // 120ms debounce window
                timeout = &ts;
            }

            int n = ::kevent(kq, nullptr, 0, events, 8, timeout);
            if (n < 0) break;
            if (n == 0) {
                if (pending_notify) {
                    pending_notify = false;
                    on_change();
                }
                continue;
            }

            bool should_stop = false;
            for (int i = 0; i < n; ++i) {
                if (static_cast<int>(events[i].ident) == stop_pipe_[0]) {
                    should_stop = true;
                    break;
                }
                pending_notify = true;
            }
            if (should_stop) break;
        }

        for (int fd : watched_fds) ::close(fd);
        ::close(kq);
    }
#endif
};

} // namespace git

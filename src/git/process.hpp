#pragma once

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace git {

// Lets another thread stop whatever child process is currently running.
class CancelToken {
public:
    void cancel() {
        cancelled_.store(true);
        if (pid_t p = pid_.load(); p > 0) ::kill(-p, SIGTERM);
    }
    bool cancelled() const { return cancelled_.load(); }

private:
    friend struct Process;
    std::atomic<bool> cancelled_{false};
    std::atomic<pid_t> pid_{0};
};

struct ProcResult {
    int code = -1; // Exit code, or -1 when the process could not start or was killed
    std::string out;
    std::string err;
    bool ok() const { return code == 0; }
};

struct ProcOptions {
    std::string input;
    bool merge_stderr = false; // Send stderr into `out`, in order
    std::vector<std::pair<std::string, std::string>> env;
    std::function<void(std::string_view)> on_output;
    CancelToken* cancel = nullptr;
};

// Runs a program directly (no shell), so no argument ever needs quoting.
// The child gets its own session without a controlling terminal: ssh or credential
// helpers fail with an error instead of drawing a password prompt over the UI.
struct Process {
    static ProcResult run(const std::vector<std::string>& args, const ProcOptions& opt = {}) {
        // A child may exit without reading its input; that must be an error code, not a signal
        static const bool sigpipe_ignored = ::signal(SIGPIPE, SIG_IGN) != SIG_ERR;
        (void)sigpipe_ignored;

        ProcResult res;
        if (opt.cancel && opt.cancel->cancelled()) return res;

        int in[2]{-1, -1}, out[2]{-1, -1}, err[2]{-1, -1};
        auto close_fd = [](int& fd) { if (fd >= 0) { ::close(fd); fd = -1; } };
        auto close_all = [&] {
            for (int* p : {in, out, err}) { close_fd(p[0]); close_fd(p[1]); }
        };
        if (!make_pipe(in) || !make_pipe(out) || (!opt.merge_stderr && !make_pipe(err))) {
            res.err = std::string("could not create pipe: ") + std::strerror(errno);
            res.out = opt.merge_stderr ? res.err : "";
            close_all();
            return res;
        }

        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, opt.merge_stderr ? out[1] : err[1], STDERR_FILENO);

        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        sigset_t defaults, mask;
        sigemptyset(&defaults);
        sigaddset(&defaults, SIGPIPE);
        sigemptyset(&mask);
        posix_spawnattr_setsigdefault(&attr, &defaults);
        posix_spawnattr_setsigmask(&attr, &mask);
        int flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID;
#if defined(__APPLE__)
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
        posix_spawnattr_setflags(&attr, static_cast<short>(flags));

        std::vector<std::string> env_store = build_env(opt.env);
        std::vector<char*> envp = pointers(env_store);
        std::vector<std::string> arg_store = args;
        std::vector<char*> argv = pointers(arg_store);

        pid_t pid = 0;
        int rc = ::posix_spawnp(&pid, argv[0], &fa, &attr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
        if (rc != 0) {
            res.err = "could not run " + args[0] + ": " + std::strerror(rc);
            if (opt.merge_stderr) res.out = res.err;
            close_all();
            return res;
        }
        if (opt.cancel) {
            opt.cancel->pid_.store(pid);
            if (opt.cancel->cancelled()) ::kill(-pid, SIGTERM);
        }

        close_fd(in[0]);
        close_fd(out[1]);
        close_fd(err[1]);
        ::fcntl(in[1], F_SETFL, ::fcntl(in[1], F_GETFL, 0) | O_NONBLOCK);
        if (opt.input.empty()) close_fd(in[1]);

        size_t written = 0;
        int status = 0;
        bool reaped = false;
        char buf[16384];

        while (out[0] >= 0 || err[0] >= 0 || in[1] >= 0) {
            pollfd fds[3] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}, {in[1], POLLOUT, 0}};
            int n = ::poll(fds, 3, 100);
            if (n < 0 && errno != EINTR) break;
            if (n == 0) {
                // A background helper (for example an ssh ControlMaster) can keep our pipes
                // open after git itself is done, so do not wait for end-of-file forever.
                if (reaped) break;
                if (::waitpid(pid, &status, WNOHANG) == pid) reaped = true;
                continue;
            }
            if (n < 0) continue;

            auto pump = [&](int idx, int& fd, std::string& sink, bool notify) {
                if (fd < 0 || !(fds[idx].revents & (POLLIN | POLLHUP | POLLERR))) return;
                ssize_t got = ::read(fd, buf, sizeof(buf));
                if (got > 0) {
                    sink.append(buf, static_cast<size_t>(got));
                    if (notify && opt.on_output) opt.on_output({buf, static_cast<size_t>(got)});
                } else if (got == 0 || errno != EINTR) {
                    close_fd(fd);
                }
            };
            pump(0, out[0], res.out, true);
            pump(1, err[0], res.err, false);

            if (in[1] >= 0 && (fds[2].revents & (POLLOUT | POLLHUP | POLLERR))) {
                ssize_t put = ::write(in[1], opt.input.data() + written, opt.input.size() - written);
                if (put > 0) written += static_cast<size_t>(put);
                else if (put < 0 && errno != EINTR && errno != EAGAIN) close_fd(in[1]);
                if (written == opt.input.size()) close_fd(in[1]);
            }
        }
        close_all();

        while (!reaped) {
            pid_t r = ::waitpid(pid, &status, 0);
            if (r == pid) reaped = true;
            else if (r < 0 && errno != EINTR) break;
        }
        if (opt.cancel) opt.cancel->pid_.store(0);
        if (reaped && WIFEXITED(status)) res.code = WEXITSTATUS(status);
        return res;
    }

private:
    static bool make_pipe(int (&p)[2]) {
#if defined(__linux__)
        return ::pipe2(p, O_CLOEXEC) == 0;
#else
        if (::pipe(p) != 0) return false;
        ::fcntl(p[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(p[1], F_SETFD, FD_CLOEXEC);
        return true;
#endif
    }

    static std::vector<char*> pointers(std::vector<std::string>& v) {
        std::vector<char*> out;
        out.reserve(v.size() + 1);
        for (auto& s : v) out.push_back(s.data());
        out.push_back(nullptr);
        return out;
    }

    static std::vector<std::string> build_env(
        const std::vector<std::pair<std::string, std::string>>& extra) {
        std::vector<std::pair<std::string, std::string>> set = {
            {"GIT_TERMINAL_PROMPT", "0"},
            {"GIT_EDITOR", "true"}, // Never open an editor inside the UI
            {"GIT_MERGE_AUTOEDIT", "no"},
            {"GIT_PAGER", "cat"},
        };
        for (const auto& e : extra) {
            bool replaced = false;
            for (auto& s : set) if (s.first == e.first) { s.second = e.second; replaced = true; }
            if (!replaced) set.push_back(e);
        }
        std::vector<std::string> env;
        for (char** p = environ; p && *p; ++p) {
            std::string_view kv = *p;
            std::string_view key = kv.substr(0, kv.find('='));
            bool skip = (key == "GPG_TTY"); // Keeps a text-mode pinentry off our screen
            for (const auto& s : set) if (key == s.first) skip = true;
            if (!skip) env.emplace_back(kv);
        }
        for (const auto& s : set) env.push_back(s.first + "=" + s.second);
        return env;
    }
};

} // namespace git

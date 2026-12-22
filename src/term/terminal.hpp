#pragma once

#include "term/input.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace term {

class Terminal {
public:
    Terminal() {
        is_tty_ = ::isatty(STDIN_FILENO) && ::isatty(STDOUT_FILENO);
        if (is_tty_) {
            ::tcgetattr(STDIN_FILENO, &orig_);
            termios raw = orig_;
            raw.c_iflag &= ~static_cast<tcflag_t>(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
            raw.c_oflag &= ~static_cast<tcflag_t>(OPOST);
            raw.c_cflag |= CS8;
            raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        }

        open_pipe(sig_pipe_);
        open_pipe(wake_pipe_);

        s_sig_write_fd_ = sig_pipe_[1];
        std::signal(SIGPIPE, SIG_IGN);
        std::signal(SIGWINCH, [](int) { signal_byte('w'); });
        // Leave through the normal exit path, so the terminal is always restored
        for (int sig : {SIGTERM, SIGHUP, SIGINT}) std::signal(sig, [](int) { signal_byte('q'); });

        if (is_tty_) {
            write_str(
                "\x1b[?1049h"   // Alternate screen buffer
                "\x1b[?25l"     // Hide hardware cursor
                "\x1b[?1003h"   // Any-event mouse tracking (enables real hover!)
                "\x1b[?1006h"   // SGR extended mouse coordinates
                "\x1b[?2004h"   // Bracketed paste (pasted text must not act as shortcuts)
                "\x1b[>1u"      // Kitty keyboard protocol (disambiguate Esc/Ctrl/Tab)
            );
        }
    }

    ~Terminal() {
        if (is_tty_) {
            write_str(
                "\x1b[<u"       // Pop Kitty keyboard protocol
                "\x1b[?2004l"
                "\x1b[?1006l"
                "\x1b[?1003l"
                "\x1b[?25h"     // Restore cursor
                "\x1b[0m"       // Reset SGR
                "\x1b[?1049l"   // Leave alternate screen
            );
            ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_);
        }
        s_sig_write_fd_ = -1;
        ::close(sig_pipe_[0]);  ::close(sig_pipe_[1]);
        ::close(wake_pipe_[0]); ::close(wake_pipe_[1]);
    }

    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    bool is_tty() const { return is_tty_; }

    // Thread-safe: call from background workers to wake the UI poll loop immediately
    void wakeup() const {
        char b = 1;
        if (wake_pipe_[1] >= 0) ignore(::write(wake_pipe_[1], &b, 1));
    }

    std::pair<int, int> size() const {
        winsize ws{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
            return {ws.ws_col, ws.ws_row};
        }
        return {100, 32};
    }

    // timeout_ms = -1 when idle (0% CPU), ~16ms while animations are running (60 FPS)
    std::vector<Event> poll_events(int timeout_ms) {
        std::vector<Event> out;
        pollfd fds[3] = {
            {STDIN_FILENO,  POLLIN, 0},
            {sig_pipe_[0],  POLLIN, 0},
            {wake_pipe_[0], POLLIN, 0},
        };
        // A lone Escape looks like the start of a sequence: give the rest a moment to arrive
        const bool pending = parser_.pending();
        if (pending) timeout_ms = timeout_ms < 0 ? kEscapeMs : std::min(timeout_ms, kEscapeMs);
        int ready = ::poll(fds, 3, timeout_ms);
        if (ready == 0 && pending) parser_.flush(out);
        if (ready <= 0) return out;

        if (fds[1].revents & POLLIN) {
            char tmp[64];
            bool quit = false;
            for (ssize_t n; (n = ::read(sig_pipe_[0], tmp, sizeof(tmp))) > 0;)
                quit |= std::find(tmp, tmp + n, 'q') != tmp + n;
            auto [w, h] = size();
            out.push_back(ResizeEvent{w, h});
            if (quit) out.push_back(HangupEvent{});
        }
        if (fds[2].revents & POLLIN) {
            char tmp[64];
            while (::read(wake_pipe_[0], tmp, sizeof(tmp)) > 0) {}
            out.push_back(WakeupEvent{});
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            char buf[4096];
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) parser_.feed({buf, static_cast<size_t>(n)}, out);
            else if (n == 0 && !(fds[0].revents & (POLLHUP | POLLERR))) {}
            else if (n == 0 || (errno != EINTR && errno != EAGAIN)) out.push_back(HangupEvent{});
        }
        return out;
    }

private:
    static inline int s_sig_write_fd_ = -1;
    bool is_tty_ = false;
    termios orig_{};
    int sig_pipe_[2]{-1, -1};
    int wake_pipe_[2]{-1, -1};

    static constexpr int kEscapeMs = 30;
    InputParser parser_;

    static void ignore(ssize_t) {}
    static void signal_byte(char b) {
        int saved = errno;
        if (s_sig_write_fd_ >= 0) ignore(::write(s_sig_write_fd_, &b, 1));
        errno = saved;
    }
    static void open_pipe(int (&p)[2]) {
        if (::pipe(p) != 0) { p[0] = p[1] = -1; return; }
        for (int fd : p) {
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
    }
    static void write_str(const char* s) { ignore(::write(STDOUT_FILENO, s, std::strlen(s))); }
};

} // namespace term

#pragma once

#include <algorithm>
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

enum class SpecialKey : uint32_t {
    None = 0,
    Escape = 27,
    Enter = 13,
    Tab = 9,
    Backspace = 127,
    Up = 0x10001,
    Down = 0x10002,
    Left = 0x10003,
    Right = 0x10004,
    Home = 0x10005,
    End = 0x10006,
    PageUp = 0x10007,
    PageDown = 0x10008,
    Delete = 0x10009,
};

struct ResizeEvent { int w, h; };
struct WakeupEvent {}; // Triggered by background worker threads

struct KeyEvent {
    uint32_t code = 0; // ASCII/Unicode codepoint OR static_cast<uint32_t>(SpecialKey::...)
    bool ctrl = false;
    bool shift = false;
    bool alt = false;

    bool is(SpecialKey k) const { return code == static_cast<uint32_t>(k); }
    bool is_char(char c) const { return !ctrl && !alt && code == static_cast<uint32_t>(c); }
    bool is_ctrl(char c) const { return ctrl && !alt && code == static_cast<uint32_t>(c); }
};

struct MouseEvent {
    enum class Kind { Move, Down, Up, WheelUp, WheelDown };
    Kind kind = Kind::Move;
    int x = 0, y = 0;
    int button = 0; // 0=left, 1=middle, 2=right, 3=none(hover)
};

using Event = std::variant<ResizeEvent, KeyEvent, MouseEvent, WakeupEvent>;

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

        ::pipe(sig_pipe_);
        ::pipe(wake_pipe_);
        set_nonblock(sig_pipe_[0]);  set_nonblock(sig_pipe_[1]);
        set_nonblock(wake_pipe_[0]); set_nonblock(wake_pipe_[1]);

        s_sig_write_fd_ = sig_pipe_[1];
        std::signal(SIGWINCH, [](int) {
            char b = 1;
            if (s_sig_write_fd_ >= 0) (void)::write(s_sig_write_fd_, &b, 1);
        });

        if (is_tty_) {
            write_str(
                "\x1b[?1049h"   // Alternate screen buffer
                "\x1b[?25l"     // Hide hardware cursor
                "\x1b[?1003h"   // Any-event mouse tracking (enables real hover!)
                "\x1b[?1006h"   // SGR extended mouse coordinates
                "\x1b[>1u"      // Kitty keyboard protocol (disambiguate Esc/Ctrl/Tab)
            );
        }
    }

    ~Terminal() {
        if (is_tty_) {
            write_str(
                "\x1b[<u"       // Pop Kitty keyboard protocol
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
        if (wake_pipe_[1] >= 0) (void)::write(wake_pipe_[1], &b, 1);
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
        int ready = ::poll(fds, 3, timeout_ms);
        if (ready <= 0) return out;

        if (fds[1].revents & POLLIN) {
            drain(sig_pipe_[0]);
            auto [w, h] = size();
            out.push_back(ResizeEvent{w, h});
        }
        if (fds[2].revents & POLLIN) {
            drain(wake_pipe_[0]);
            out.push_back(WakeupEvent{});
        }
        if (fds[0].revents & POLLIN) {
            char buf[4096];
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) parse_input(buf, static_cast<size_t>(n), out);
        }
        return out;
    }

private:
    static inline int s_sig_write_fd_ = -1;
    bool is_tty_ = false;
    termios orig_{};
    int sig_pipe_[2]{-1, -1};
    int wake_pipe_[2]{-1, -1};

    static void set_nonblock(int fd) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    }
    static void drain(int fd) {
        char tmp[64];
        while (::read(fd, tmp, sizeof(tmp)) > 0) {}
    }
    static void write_str(const char* s) {
        (void)::write(STDOUT_FILENO, s, std::strlen(s));
    }

    void parse_input(const char* buf, size_t len, std::vector<Event>& out) {
        size_t i = 0;
        while (i < len) {
            unsigned char ch = static_cast<unsigned char>(buf[i]);
            if (ch == 0x1b) {
                if (i + 1 < len && buf[i + 1] == '[') {
                    size_t next = parse_csi(buf, len, i + 2, out);
                    if (next > i) { i = next; continue; }
                }
                if (i + 1 < len && buf[i + 1] == 'O' && i + 2 < len) {
                    // SS3 arrow keys (some terminals)
                    switch (buf[i + 2]) {
                        case 'A': out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Up)}); break;
                        case 'B': out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Down)}); break;
                        case 'C': out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Right)}); break;
                        case 'D': out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Left)}); break;
                        default: break;
                    }
                    i += 3;
                    continue;
                }
                out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Escape)});
                ++i;
            } else if (ch == '\r' || ch == '\n') {
                out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Enter)});
                ++i;
            } else if (ch == '\t') {
                out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Tab)});
                ++i;
            } else if (ch == 127 || ch == 8) {
                out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Backspace)});
                ++i;
            } else if (ch >= 1 && ch <= 26) {
                // Legacy Ctrl+A..Z fallback
                out.push_back(KeyEvent{static_cast<uint32_t>('a' + ch - 1), true});
                ++i;
            } else {
                out.push_back(KeyEvent{ch});
                ++i;
            }
        }
    }

    size_t parse_csi(const char* buf, size_t len, size_t i, std::vector<Event>& out) {
        if (i >= len) return 0;

        // 1. SGR Extended Mouse: \x1b[<Cb;Cx;CyM or m
        if (buf[i] == '<') {
            int vals[3]{0, 0, 0}, idx = 0;
            size_t j = i + 1;
            while (j < len && idx < 3) {
                if (buf[j] >= '0' && buf[j] <= '9') {
                    vals[idx] = vals[idx] * 10 + (buf[j] - '0');
                } else if (buf[j] == ';') {
                    ++idx;
                } else if (buf[j] == 'M' || buf[j] == 'm') {
                    int cb = vals[0];
                    int cx = vals[1] - 1;
                    int cy = vals[2] - 1;
                    MouseEvent me{};
                    me.x = cx;
                    me.y = cy;
                    if (cb & 64) {
                        me.kind = (cb & 1) ? MouseEvent::Kind::WheelDown
                                           : MouseEvent::Kind::WheelUp;
                    } else if (cb & 32) {
                        me.kind = MouseEvent::Kind::Move;
                        me.button = cb & 3;
                    } else {
                        me.kind = (buf[j] == 'M') ? MouseEvent::Kind::Down
                                                  : MouseEvent::Kind::Up;
                        me.button = cb & 3;
                    }
                    out.push_back(me);
                    return j + 1;
                } else {
                    return 0;
                }
                ++j;
            }
            return 0;
        }

        // 2. Parse numeric CSI parameters (handles arrows, PageUp/Down, AND Kitty 'u')
        int vals[3]{0, 0, 0};
        int count = 0;
        bool has_num = false;
        size_t j = i;
        while (j < len) {
            char c = buf[j];
            if (c >= '0' && c <= '9') {
                if (count < 3) vals[count] = vals[count] * 10 + (c - '0');
                has_num = true;
            } else if (c == ';') {
                if (count < 3) ++count;
                has_num = false;
            } else if (c >= 0x40 && c <= 0x7E) {
                if (has_num && count < 3) ++count;
                int mods = (count >= 2 && vals[1] > 0) ? (vals[1] - 1) : 0;
                bool shift = (mods & 1) != 0;
                bool alt   = (mods & 2) != 0;
                bool ctrl  = (mods & 4) != 0;

                if (c == 'u' && count >= 1) {
                    // Kitty keyboard protocol: \x1b[code;modsu
                    uint32_t code = static_cast<uint32_t>(vals[0]);
                    if (code == 27) code = static_cast<uint32_t>(SpecialKey::Escape);
                    else if (code == 13) code = static_cast<uint32_t>(SpecialKey::Enter);
                    else if (code == 9) code = static_cast<uint32_t>(SpecialKey::Tab);
                    else if (code == 127) code = static_cast<uint32_t>(SpecialKey::Backspace);
                    out.push_back(KeyEvent{code, ctrl, shift, alt});
                } else if (c == 'A') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Up), ctrl, shift, alt});
                } else if (c == 'B') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Down), ctrl, shift, alt});
                } else if (c == 'C') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Right), ctrl, shift, alt});
                } else if (c == 'D') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Left), ctrl, shift, alt});
                } else if (c == 'H') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Home), ctrl, shift, alt});
                } else if (c == 'F') {
                    out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::End), ctrl, shift, alt});
                } else if (c == '~' && count >= 1) {
                    switch (vals[0]) {
                        case 3: out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::Delete), ctrl, shift, alt}); break;
                        case 5: out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::PageUp), ctrl, shift, alt}); break;
                        case 6: out.push_back(KeyEvent{static_cast<uint32_t>(SpecialKey::PageDown), ctrl, shift, alt}); break;
                        default: break;
                    }
                }
                return j + 1;
            } else {
                return 0;
            }
            ++j;
        }
        return 0;
    }
};

} // namespace term

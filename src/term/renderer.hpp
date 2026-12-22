#pragma once

#include "canvas.hpp"

#include <cerrno>
#include <cstdio>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace term {

class Renderer {
public:
    void invalidate() { force_full_ = true; }

    void present(const Canvas& back) {
        const int w = back.width();
        const int h = back.height();
        if (w <= 0 || h <= 0) return;

        if (front_.width() != w || front_.height() != h) {
            front_.resize(w, h);
            force_full_ = true;
        }

        out_.clear();
        if (out_.capacity() < 65536) out_.reserve(65536);

        // DEC 2026: Synchronized Output prevents tearing and flicker completely
        out_ += "\x1b[?2026h";

        int cur_x = -1, cur_y = -1;
        Rgba cur_fg{0, 0, 0, 0};
        Rgba cur_bg{0, 0, 0, 0};
        uint16_t cur_style = 0xFFFF;

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const Cell& next = back.at(x, y);
                Cell& prev = front_.at(x, y);
                if (!force_full_ && next == prev) continue;
                prev = next;

                if (next.width == 0) continue;

                if (cur_x != x || cur_y != y) {
                    append_move(x + 1, y + 1);
                    cur_x = x;
                    cur_y = y;
                }

                if (next.style != cur_style) {
                    append_style(next.style);
                    cur_style = next.style;
                    cur_fg = {0, 0, 0, 0};
                    cur_bg = {0, 0, 0, 0};
                }
                if (next.fg != cur_fg) {
                    append_rgb(38, next.fg);
                    cur_fg = next.fg;
                }
                if (next.bg != cur_bg) {
                    append_rgb(48, next.bg);
                    cur_bg = next.bg;
                }

                out_.append(next.utf8, next.len);
                // Terminals disagree about the width of some characters: after anything but
                // ASCII and box lines, place the cursor explicitly again.
                auto b0 = static_cast<uint8_t>(next.utf8[0]), b1 = static_cast<uint8_t>(next.utf8[1]);
                bool box = next.len == 3 && b0 == 0xE2 && (b1 == 0x94 || b1 == 0x95);
                cur_x = (next.len == 1 || box) ? cur_x + 1 : -1;
            }
        }

        out_ += "\x1b[?2026l";
        force_full_ = false;

        // Flush entire frame in a single write loop
        const char* p = out_.data();
        size_t rem = out_.size();
        while (rem > 0) {
            ssize_t n = ::write(STDOUT_FILENO, p, rem);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd pfd{STDOUT_FILENO, POLLOUT, 0};
                ::poll(&pfd, 1, 1000);
                continue;
            }
            if (n <= 0) { force_full_ = true; break; }
            p += n;
            rem -= static_cast<size_t>(n);
        }
    }

private:
    void append_uint(int v) {
        char buf[16];
        int n = std::snprintf(buf, sizeof(buf), "%d", v);
        out_.append(buf, static_cast<size_t>(n));
    }

    void append_move(int col, int row) {
        out_ += "\x1b[";
        append_uint(row);
        out_ += ';';
        append_uint(col);
        out_ += 'H';
    }

    void append_rgb(int code, Rgba c) {
        out_ += "\x1b[";
        append_uint(code);
        out_ += ";2;";
        append_uint(c.r);
        out_ += ';';
        append_uint(c.g);
        out_ += ';';
        append_uint(c.b);
        out_ += 'm';
    }

    void append_style(uint16_t s) {
        out_ += "\x1b[0";
        if (s & StyleBold)      out_ += ";1";
        if (s & StyleDim)       out_ += ";2";
        if (s & StyleItalic)    out_ += ";3";
        if (s & StyleUnderline) out_ += ";4";
        if (s & StyleCurlyUl)   out_ += ";4:3";
        out_ += 'm';
    }

    Canvas front_;
    std::string out_;
    bool force_full_ = true;
};

} // namespace term

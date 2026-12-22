#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace term {

struct Rgba {
    uint8_t r = 0, g = 0, b = 0, a = 255;

    static constexpr Rgba hex(uint32_t rgb, uint8_t alpha = 255) {
        return {
            static_cast<uint8_t>((rgb >> 16) & 0xFF),
            static_cast<uint8_t>((rgb >> 8) & 0xFF),
            static_cast<uint8_t>(rgb & 0xFF),
            alpha
        };
    }

    constexpr Rgba with_alpha(uint8_t alpha) const {
        return {r, g, b, alpha};
    }

    // Porter-Duff source-over blending (src over opaque dst)
    static constexpr Rgba blend(Rgba dst, Rgba src) {
        if (src.a == 255) return src;
        if (src.a == 0) return dst;
        uint32_t a = src.a;
        uint32_t inv = 255 - a;
        return {
            static_cast<uint8_t>((src.r * a + dst.r * inv) / 255),
            static_cast<uint8_t>((src.g * a + dst.g * inv) / 255),
            static_cast<uint8_t>((src.b * a + dst.b * inv) / 255),
            255
        };
    }

    bool operator==(const Rgba&) const = default;
};

enum Style : uint16_t {
    StyleNone      = 0,
    StyleBold      = 1 << 0,
    StyleDim       = 1 << 1,
    StyleItalic    = 1 << 2,
    StyleUnderline = 1 << 3,
    StyleCurlyUl   = 1 << 4,
};

struct Cell {
    char utf8[16] = {' '};
    uint8_t len = 1;
    uint8_t width = 1; // 1 = normal, 2 = wide glyph, 0 = continuation cell
    Rgba fg = Rgba::hex(0xc0caf5);
    Rgba bg = Rgba::hex(0x1a1b26);
    uint16_t style = StyleNone;

    bool operator==(const Cell& o) const {
        return len == o.len && width == o.width && fg == o.fg &&
               bg == o.bg && style == o.style &&
               std::memcmp(utf8, o.utf8, len) == 0;
    }
};

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;

    bool contains(int px, int py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
    int right() const { return x + w; }
    int bottom() const { return y + h; }
};

class Canvas {
public:
    void resize(int w, int h) {
        w_ = std::max(0, w);
        h_ = std::max(0, h);
        cells_.assign(static_cast<size_t>(w_ * h_), Cell{});
        clip_ = {0, 0, w_, h_};
    }

    int width() const { return w_; }
    int height() const { return h_; }

    void set_clip(Rect r) {
        int x0 = std::clamp(r.x, 0, w_);
        int y0 = std::clamp(r.y, 0, h_);
        int x1 = std::clamp(r.x + r.w, 0, w_);
        int y1 = std::clamp(r.y + r.h, 0, h_);
        clip_ = {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    }

    void reset_clip() { clip_ = {0, 0, w_, h_}; }
    Rect clip() const { return clip_; }

    void clear(Rgba bg) {
        reset_clip();
        fill_rect({0, 0, w_, h_}, bg);
    }

    // Solid surface fill OR translucent overlay scrim / hover highlight
    void fill_rect(Rect r, Rgba bg) {
        int x0 = std::max(r.x, clip_.x);
        int y0 = std::max(r.y, clip_.y);
        int x1 = std::min(r.x + r.w, clip_.x + clip_.w);
        int y1 = std::min(r.y + r.h, clip_.y + clip_.h);
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                Cell& c = at(x, y);
                if (bg.a == 255) {
                    c = Cell{};
                    c.bg = bg;
                } else {
                    c.bg = Rgba::blend(c.bg, bg);
                    c.fg = Rgba::blend(c.fg, bg);
                }
            }
        }
    }

    // Subtle 1-cell border using rounded Unicode hairlines (for floating modals/cards)
    void draw_rounded_border(Rect r, Rgba fg) {
        if (r.w < 2 || r.h < 2) return;
        draw_glyph(r.x, r.y, "╭", fg);
        draw_glyph(r.right() - 1, r.y, "╮", fg);
        draw_glyph(r.x, r.bottom() - 1, "╰", fg);
        draw_glyph(r.right() - 1, r.bottom() - 1, "╯", fg);
        for (int x = r.x + 1; x < r.right() - 1; ++x) {
            draw_glyph(x, r.y, "─", fg);
            draw_glyph(x, r.bottom() - 1, "─", fg);
        }
        for (int y = r.y + 1; y < r.bottom() - 1; ++y) {
            draw_glyph(r.x, y, "│", fg);
            draw_glyph(r.right() - 1, y, "│", fg);
        }
    }

    // Soft drop shadow for floating dialogs & toasts
    void draw_shadow(Rect modal, uint8_t strength = 115) {
        Rgba shadow{0, 0, 0, strength};
        fill_rect({modal.right(), modal.y + 1, 2, modal.h}, shadow);
        fill_rect({modal.x + 2, modal.bottom(), std::max(0, modal.w - 2), 1}, shadow);
    }

    // Draw a subtle vertical hairline divider
    void draw_vline(int x, int y, int h, Rgba fg, std::string_view glyph = "│") {
        for (int dy = 0; dy < h; ++dy) {
            draw_glyph(x, y + dy, glyph, fg);
        }
    }

    // Draw a subtle horizontal hairline divider
    void draw_hline(int x, int y, int w, Rgba fg, std::string_view glyph = "─") {
        for (int dx = 0; dx < w; ++dx) {
            draw_glyph(x + dx, y, glyph, fg);
        }
    }

    void draw_glyph(int x, int y, std::string_view utf8_char, Rgba fg,
                    uint16_t style = StyleNone, Rgba bg = {0, 0, 0, 0}) {
        if (!clip_.contains(x, y) || utf8_char.empty()) return;
        Cell& c = at(x, y);
        uint8_t n = static_cast<uint8_t>(std::min<size_t>(utf8_char.size(), sizeof(c.utf8)));
        std::memcpy(c.utf8, utf8_char.data(), n);
        c.len = n;
        c.width = 1;
        if (bg.a > 0) c.bg = Rgba::blend(c.bg, bg);
        c.fg = Rgba::blend(c.bg, fg);
        c.style = style;
    }

    // Draws UTF-8 text left-to-right, truncating cleanly at clip boundary.
    // Returns final x cursor position.
    int draw_text(int x, int y, std::string_view text, Rgba fg,
                  uint16_t style = StyleNone, Rgba bg = {0, 0, 0, 0}) {
        if (y < clip_.y || y >= clip_.bottom()) return x;
        size_t i = 0;
        while (i < text.size() && x < clip_.right()) {
            uint8_t b = static_cast<uint8_t>(text[i]);
            uint8_t clen = 1;
            if (b >= 0xF0)      clen = 4;
            else if (b >= 0xE0) clen = 3;
            else if (b >= 0xC0) clen = 2;
            if (i + clen > text.size()) break;

            if (text[i] == '\t') {
                for (int sp = 0; sp < 4 && x < clip_.right(); ++sp, ++x) {
                    if (x >= clip_.x) draw_glyph(x, y, " ", fg, style, bg);
                }
                i += 1;
                continue;
            }
            if (b < 0x20) {
                i += 1;
                continue;
            }

            if (x >= clip_.x) {
                draw_glyph(x, y, text.substr(i, clen), fg, style, bg);
            }
            i += clen;
            ++x;
        }
        return x;
    }

    // Draws text truncated with "…" if it exceeds max_cols
    int draw_text_clipped(int x, int y, int max_cols, std::string_view text, Rgba fg,
                          uint16_t style = StyleNone, Rgba bg = {0, 0, 0, 0}) {
        if (max_cols <= 0) return x;
        int cols = utf8_cols(text);
        if (cols <= max_cols) {
            return draw_text(x, y, text, fg, style, bg);
        }
        Rect prev = clip_;
        set_clip({std::max(prev.x, x), prev.y,
                  std::min(prev.right(), x + std::max(0, max_cols - 1)) - std::max(prev.x, x),
                  prev.h});
        int end_x = draw_text(x, y, text, fg, style, bg);
        clip_ = prev;
        if (max_cols >= 1) {
            draw_glyph(x + max_cols - 1, y, "…", fg, style, bg);
        }
        return std::min(x + max_cols, end_x + 1);
    }

    // Draws a pill badge: padded label with elevated background color
    Rect draw_pill(int x, int y, std::string_view label, Rgba fg, Rgba bg,
                   uint16_t style = StyleNone) {
        int w = utf8_cols(label) + 2;
        Rect r{x, y, w, 1};
        fill_rect(r, bg);
        draw_text(x + 1, y, label, fg, style);
        return r;
    }

    static int utf8_cols(std::string_view text) {
        int cols = 0;
        size_t i = 0;
        while (i < text.size()) {
            uint8_t b = static_cast<uint8_t>(text[i]);
            uint8_t clen = (b >= 0xF0) ? 4 : (b >= 0xE0) ? 3 : (b >= 0xC0) ? 2 : 1;
            if (text[i] == '\t') cols += 4;
            else if (b >= 0x20)  cols += 1;
            i += clen;
        }
        return cols;
    }

    Cell& at(int x, int y) { return cells_[static_cast<size_t>(y * w_ + x)]; }
    const Cell& at(int x, int y) const { return cells_[static_cast<size_t>(y * w_ + x)]; }

private:
    int w_ = 0, h_ = 0;
    Rect clip_{};
    std::vector<Cell> cells_;
};

} // namespace term

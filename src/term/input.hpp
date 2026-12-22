#pragma once

#include "term/utf8.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace term {

enum class SpecialKey : uint32_t {
    None = 0,
    Escape = 27,
    Enter = 13,
    Tab = 9,
    Backspace = 127,
    // Outside the Unicode range, so they never collide with typed characters
    Up = 0x110001,
    Down,
    Left,
    Right,
    Home,
    End,
    PageUp,
    PageDown,
    Delete,
};

struct ResizeEvent { int w, h; };
struct WakeupEvent {}; // Triggered by background worker threads
struct HangupEvent {}; // The terminal went away or we were asked to terminate
struct PasteEvent { std::string text; };

struct KeyEvent {
    uint32_t code = 0; // Unicode codepoint OR static_cast<uint32_t>(SpecialKey::...)
    bool ctrl = false;
    bool shift = false;
    bool alt = false;

    bool is(SpecialKey k) const { return code == static_cast<uint32_t>(k); }
    bool is_char(char c) const { return !ctrl && !alt && code == static_cast<uint32_t>(c); }
    bool is_ctrl(char c) const { return ctrl && !alt && code == static_cast<uint32_t>(c); }
    bool is_text() const { return !ctrl && !alt && code >= 32 && code != 127 && code <= 0x10FFFF; }
};

struct MouseEvent {
    enum class Kind { Move, Down, Up, WheelUp, WheelDown };
    Kind kind = Kind::Move;
    int x = 0, y = 0;
    int button = 0; // 0=left, 1=middle, 2=right, 3=none(hover)
};

using Event = std::variant<ResizeEvent, KeyEvent, MouseEvent, WakeupEvent, PasteEvent, HangupEvent>;

// Turns raw terminal bytes into events. Sequences may arrive split over several reads, and
// unknown sequences are swallowed whole: their letters must never act as shortcuts.
class InputParser {
public:
    void feed(std::string_view bytes, std::vector<Event>& out) {
        buf_ += bytes;
        size_t i = 0;
        while (i < buf_.size()) {
            size_t used = pasting_ ? take_paste(i, out) : take(i, false, out);
            if (used == 0) break;
            i += used;
        }
        buf_.erase(0, i);
    }

    // True while an unfinished sequence waits for more bytes (or is a lone Escape key)
    bool pending() const { return !pasting_ && !buf_.empty(); }

    // Nothing more arrived: decide what the unfinished bytes were
    void flush(std::vector<Event>& out) {
        if (!pending()) return;
        std::string rest;
        rest.swap(buf_);
        if (rest[0] == '\x1b' && rest.size() == 1) out.push_back(key(SpecialKey::Escape));
    }

private:
    std::string buf_;
    std::string paste_;
    bool pasting_ = false;

    static KeyEvent key(SpecialKey k, bool ctrl = false, bool shift = false, bool alt = false) {
        return KeyEvent{static_cast<uint32_t>(k), ctrl, shift, alt};
    }

    size_t take_paste(size_t i, std::vector<Event>& out) {
        static constexpr std::string_view kEnd = "\x1b[201~";
        size_t end = buf_.find(kEnd, i);
        if (end == std::string::npos) {
            // Keep a tail that may be the start of the end marker
            size_t left = buf_.size() - i;
            if (left < kEnd.size()) return 0;
            size_t n = left - (kEnd.size() - 1);
            paste_.append(buf_, i, n);
            return n;
        }
        paste_.append(buf_, i, end - i);
        std::string text;
        for (size_t k = 0; k < paste_.size(); ++k) {
            if (paste_[k] != '\r') { text += paste_[k]; continue; }
            text += '\n';
            if (k + 1 < paste_.size() && paste_[k + 1] == '\n') ++k;
        }
        out.push_back(PasteEvent{std::move(text)});
        paste_.clear();
        pasting_ = false;
        return end + kEnd.size() - i;
    }

    // Returns the bytes used, or 0 when more input is needed
    size_t take(size_t i, bool alt, std::vector<Event>& out) {
        const size_t left = buf_.size() - i;
        auto ch = static_cast<unsigned char>(buf_[i]);
        if (ch == 0x1b) {
            if (alt) return 0; // Not reached: ESC ESC is handled below
            if (left < 2) return 0;
            char next = buf_[i + 1];
            if (next == '[') return take_csi(i, out);
            if (next == 'O') return take_ss3(i, out);
            if (next == '\x1b') { out.push_back(key(SpecialKey::Escape)); return 1; }
            size_t used = take(i + 1, true, out);
            return used == 0 ? 0 : used + 1;
        }
        if (ch == '\r' || ch == '\n') out.push_back(key(SpecialKey::Enter, false, false, alt));
        else if (ch == '\t') out.push_back(key(SpecialKey::Tab, false, false, alt));
        else if (ch == 127 || ch == 8) out.push_back(key(SpecialKey::Backspace, false, false, alt));
        else if (ch >= 1 && ch <= 26) out.push_back(KeyEvent{static_cast<uint32_t>('a' + ch - 1), true, false, alt});
        else if (ch < 32) return 1;
        else if (ch < 0x80) out.push_back(KeyEvent{ch, false, false, alt});
        else {
            size_t need = ch > 0xF4 || ch < 0xC2 ? 1 : ch >= 0xF0 ? 4 : ch >= 0xE0 ? 3 : 2;
            if (left < need) return 0;
            DecodedChar d = decode_utf8(buf_, i);
            if (d.valid && d.cp >= 0xA0) out.push_back(KeyEvent{d.cp, false, false, alt});
            return d.len;
        }
        return 1;
    }

    size_t take_ss3(size_t i, std::vector<Event>& out) {
        if (buf_.size() - i < 3) return 0;
        switch (buf_[i + 2]) {
            case 'A': out.push_back(key(SpecialKey::Up)); break;
            case 'B': out.push_back(key(SpecialKey::Down)); break;
            case 'C': out.push_back(key(SpecialKey::Right)); break;
            case 'D': out.push_back(key(SpecialKey::Left)); break;
            case 'H': out.push_back(key(SpecialKey::Home)); break;
            case 'F': out.push_back(key(SpecialKey::End)); break;
            case 'M': out.push_back(key(SpecialKey::Enter)); break;
            default: break;
        }
        return 3;
    }

    size_t take_csi(size_t i, std::vector<Event>& out) {
        size_t j = i + 2;
        while (j < buf_.size() && buf_[j] >= 0x20 && buf_[j] <= 0x3F) ++j;
        if (j >= buf_.size()) return 0;
        const char fin = buf_[j];
        const std::string_view params(buf_.data() + i + 2, j - i - 2);
        if (fin < 0x40 || fin > 0x7E) return j - i; // Broken sequence: drop it, keep the odd byte
        if (fin == '[' && params.empty()) {         // Linux console function keys: ESC [ [ A
            return j + 1 < buf_.size() ? j + 2 - i : 0;
        }
        const size_t used = j + 1 - i;

        if (!params.empty() && params[0] == '<') {
            if (fin == 'M' || fin == 'm') mouse(numbers(params.substr(1)), fin == 'M', out);
            return used;
        }
        if (!params.empty() && (params[0] < '0' || params[0] > ';')) return used; // Private replies

        std::vector<int> v = numbers(params);
        const int first = v.empty() ? 0 : v[0];
        const int mods = v.size() > 1 && v[1] > 0 ? v[1] - 1 : 0;
        const bool shift = mods & 1, alt = mods & 2, ctrl = mods & 4;
        auto special = [&](SpecialKey k) { out.push_back(key(k, ctrl, shift, alt)); };

        switch (fin) {
            case 'A': special(SpecialKey::Up); break;
            case 'B': special(SpecialKey::Down); break;
            case 'C': special(SpecialKey::Right); break;
            case 'D': special(SpecialKey::Left); break;
            case 'H': special(SpecialKey::Home); break;
            case 'F': special(SpecialKey::End); break;
            case 'Z': out.push_back(key(SpecialKey::Tab, false, true)); break;
            case 'u': kitty(first, ctrl, shift, alt, out); break;
            case '~':
                switch (first) {
                    case 1: case 7: special(SpecialKey::Home); break;
                    case 3: special(SpecialKey::Delete); break;
                    case 4: case 8: special(SpecialKey::End); break;
                    case 5: special(SpecialKey::PageUp); break;
                    case 6: special(SpecialKey::PageDown); break;
                    case 200: pasting_ = true; break;
                    default: break;
                }
                break;
            default: break;
        }
        return used;
    }

    static void kitty(int code, bool ctrl, bool shift, bool alt, std::vector<Event>& out) {
        static constexpr std::string_view kKeypad = "0123456789./*-+";
        static constexpr SpecialKey kNav[] = {
            SpecialKey::Left, SpecialKey::Right, SpecialKey::Up, SpecialKey::Down,
            SpecialKey::PageUp, SpecialKey::PageDown, SpecialKey::Home, SpecialKey::End};
        auto cp = static_cast<uint32_t>(std::max(0, code));
        if (cp >= 57399 && cp < 57399 + kKeypad.size()) cp = static_cast<uint32_t>(kKeypad[cp - 57399]);
        else if (cp == 57414) cp = static_cast<uint32_t>(SpecialKey::Enter);
        else if (cp == 57415) cp = '=';
        else if (cp >= 57417 && cp <= 57424) cp = static_cast<uint32_t>(kNav[cp - 57417]);
        else if (cp == 57426) cp = static_cast<uint32_t>(SpecialKey::Delete);
        else if (cp >= 57344 && cp <= 63743) return; // Other function and modifier keys
        if (cp != 0 && cp <= static_cast<uint32_t>(SpecialKey::Delete)) out.push_back(KeyEvent{cp, ctrl, shift, alt});
    }

    static void mouse(const std::vector<int>& v, bool press, std::vector<Event>& out) {
        if (v.size() < 3) return;
        const int cb = v[0];
        MouseEvent me{};
        me.x = v[1] - 1;
        me.y = v[2] - 1;
        me.button = cb & 3;
        if (cb & 128) return; // Extra side buttons
        if (cb & 64) {
            if (me.button > 1) return; // Horizontal wheel
            me.kind = me.button ? MouseEvent::Kind::WheelDown : MouseEvent::Kind::WheelUp;
        } else if (cb & 32) {
            me.kind = MouseEvent::Kind::Move;
        } else {
            me.kind = press ? MouseEvent::Kind::Down : MouseEvent::Kind::Up;
        }
        out.push_back(me);
    }

    // "97:65;5:1" gives {97, 5}: sub-parameters after ':' are not needed
    static std::vector<int> numbers(std::string_view s) {
        std::vector<int> v;
        if (s.empty()) return v;
        v.push_back(0);
        bool sub = false;
        for (char c : s) {
            if (c == ';') { v.push_back(0); sub = false; }
            else if (c == ':') sub = true;
            else if (!sub && c >= '0' && c <= '9' && v.back() < 10000000) v.back() = v.back() * 10 + (c - '0');
        }
        return v;
    }
};

} // namespace term

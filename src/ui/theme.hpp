#pragma once

#include "diff/highlighter.hpp"
#include "term/canvas.hpp"
#include <string_view>

namespace ui {

using term::Rgba;

struct Theme {
    std::string_view name;

    // Elevation tiers (surface contrast replaces noisy ASCII box borders)
    Rgba bg_bar;        // Top & bottom chrome bars
    Rgba bg_sidebar;    // Left navigation rail
    Rgba bg_canvas;     // Primary diff / graph stage
    Rgba bg_elevated;   // Hunk headers, pills, cards
    Rgba bg_modal;      // Floating modals & palettes
    Rgba bg_input;      // Text input field background
    Rgba bg_selected;   // Active row selection
    Rgba hover_tint;    // Translucent alpha overlay on mouse hover
    Rgba scrim;         // Alpha backdrop behind modals

    // Typography hierarchy
    Rgba text_primary;
    Rgba text_secondary;
    Rgba text_muted;

    // Hairline dividers
    Rgba divider;
    Rgba divider_active;

    // Semantic accents
    Rgba accent;
    Rgba accent_fg;
    Rgba green;
    Rgba red;
    Rgba yellow;
    Rgba purple;
    Rgba cyan;
    Rgba orange;

    // Diff line surface tints + intra-line word-diff highlights
    Rgba diff_add_bg;
    Rgba diff_add_word_bg;
    Rgba diff_del_bg;
    Rgba diff_del_word_bg;
    Rgba diff_hunk_bg;

    Rgba token_color(diff::TokenKind tk) const {
        switch (tk) {
            case diff::TokenKind::Keyword:  return purple;
            case diff::TokenKind::Type:     return cyan;
            case diff::TokenKind::String:   return green;
            case diff::TokenKind::Number:   return orange;
            case diff::TokenKind::Comment:  return text_muted;
            case diff::TokenKind::Preproc:  return red;
            case diff::TokenKind::Function: return accent;
            case diff::TokenKind::Operator: return cyan;
            case diff::TokenKind::Plain:
            default:                        return text_primary;
        }
    }
};

inline constexpr Theme kTokyoNight = {
    .name             = "Tokyo Night",
    .bg_bar           = Rgba::hex(0x13141c),
    .bg_sidebar       = Rgba::hex(0x161722),
    .bg_canvas        = Rgba::hex(0x1a1b26),
    .bg_elevated      = Rgba::hex(0x232638),
    .bg_modal         = Rgba::hex(0x1f2233),
    .bg_input         = Rgba::hex(0x151724),
    .bg_selected      = Rgba::hex(0x292e46),
    .hover_tint       = Rgba{255, 255, 255, 16},
    .scrim            = Rgba{5, 6, 12, 145},

    .text_primary     = Rgba::hex(0xc8d3f5),
    .text_secondary   = Rgba::hex(0x828bb8),
    .text_muted       = Rgba::hex(0x545c7e),

    .divider          = Rgba::hex(0x26293d),
    .divider_active   = Rgba::hex(0x7aa2f7),

    .accent           = Rgba::hex(0x7aa2f7),
    .accent_fg        = Rgba::hex(0x13141c),
    .green            = Rgba::hex(0x9ece6a),
    .red              = Rgba::hex(0xf7768e),
    .yellow           = Rgba::hex(0xe0af68),
    .purple           = Rgba::hex(0xbb9af7),
    .cyan             = Rgba::hex(0x7dcfff),
    .orange           = Rgba::hex(0xff9e64),

    .diff_add_bg      = Rgba::hex(0x1c2b27),
    .diff_add_word_bg = Rgba::hex(0x2a4a3c),
    .diff_del_bg      = Rgba::hex(0x2f1e29),
    .diff_del_word_bg = Rgba::hex(0x542b3c),
    .diff_hunk_bg     = Rgba::hex(0x212437),
};

inline constexpr Theme kCatppuccinMocha = {
    .name             = "Catppuccin Mocha",
    .bg_bar           = Rgba::hex(0x11111b),
    .bg_sidebar       = Rgba::hex(0x181825),
    .bg_canvas        = Rgba::hex(0x1e1e2e),
    .bg_elevated      = Rgba::hex(0x2a2b3d),
    .bg_modal         = Rgba::hex(0x232436),
    .bg_input         = Rgba::hex(0x181825),
    .bg_selected      = Rgba::hex(0x313244),
    .hover_tint       = Rgba{255, 255, 255, 16},
    .scrim            = Rgba{8, 8, 14, 145},

    .text_primary     = Rgba::hex(0xcdd6f4),
    .text_secondary   = Rgba::hex(0xa6adc8),
    .text_muted       = Rgba::hex(0x6c7086),

    .divider          = Rgba::hex(0x2c2d3e),
    .divider_active   = Rgba::hex(0x89b4fa),

    .accent           = Rgba::hex(0x89b4fa),
    .accent_fg        = Rgba::hex(0x11111b),
    .green            = Rgba::hex(0xa6e3a1),
    .red              = Rgba::hex(0xf38ba8),
    .yellow           = Rgba::hex(0xf9e2af),
    .purple           = Rgba::hex(0xcba6f7),
    .cyan             = Rgba::hex(0x89dceb),
    .orange           = Rgba::hex(0xfab387),

    .diff_add_bg      = Rgba::hex(0x1f2e28),
    .diff_add_word_bg = Rgba::hex(0x2e4e3f),
    .diff_del_bg      = Rgba::hex(0x321f2a),
    .diff_del_word_bg = Rgba::hex(0x572c3f),
    .diff_hunk_bg     = Rgba::hex(0x252639),
};

} // namespace ui

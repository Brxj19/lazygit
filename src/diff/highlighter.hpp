#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace diff {

enum class TokenKind : uint8_t {
    Plain,
    Keyword,
    Type,
    String,
    Number,
    Comment,
    Preproc,
    Function,
    Operator,
};

struct TokenSpan {
    size_t start = 0;
    size_t len = 0;
    TokenKind kind = TokenKind::Plain;
};

enum class Language {
    Plain,
    Cpp,
    Python,
    JsTs,
    Rust,
    Go,
    Shell,
    Json,
    CMake,
};

inline Language detect_language(std::string_view path) {
    auto dot = path.rfind('.');
    auto slash = path.rfind('/');
    std::string_view name = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
    if (name == "CMakeLists.txt") return Language::CMake;
    if (dot == std::string_view::npos) return Language::Plain;

    std::string_view ext = path.substr(dot + 1);
    if (ext == "cpp" || ext == "cc" || ext == "cxx" || ext == "c" ||
        ext == "hpp" || ext == "hh" || ext == "hxx" || ext == "h" || ext == "mm")
        return Language::Cpp;
    if (ext == "py" || ext == "pyi") return Language::Python;
    if (ext == "js" || ext == "jsx" || ext == "ts" || ext == "tsx" || ext == "mjs" || ext == "cjs")
        return Language::JsTs;
    if (ext == "rs") return Language::Rust;
    if (ext == "go") return Language::Go;
    if (ext == "sh" || ext == "bash" || ext == "zsh") return Language::Shell;
    if (ext == "json" || ext == "jsonc") return Language::Json;
    if (ext == "cmake") return Language::CMake;
    return Language::Plain;
}

class SyntaxHighlighter {
public:
    static std::vector<TokenSpan> highlight_line(std::string_view line, Language lang) {
        std::vector<TokenSpan> out;
        if (line.empty() || lang == Language::Plain) {
            if (!line.empty()) out.push_back({0, line.size(), TokenKind::Plain});
            return out;
        }

        const bool hash_comments = (lang == Language::Python || lang == Language::Shell || lang == Language::CMake);
        const bool slash_comments = (lang == Language::Cpp || lang == Language::JsTs ||
                                     lang == Language::Rust || lang == Language::Go || lang == Language::Json);

        size_t i = 0;
        const size_t n = line.size();

        // Preprocessor line in C/C++
        if (lang == Language::Cpp) {
            size_t ws = 0;
            while (ws < n && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
            if (ws < n && line[ws] == '#') {
                size_t end = ws + 1;
                while (end < n && std::isalpha(static_cast<unsigned char>(line[end]))) ++end;
                if (ws > 0) out.push_back({0, ws, TokenKind::Plain});
                out.push_back({ws, end - ws, TokenKind::Preproc});
                i = end;
            }
        }

        while (i < n) {
            char c = line[i];

            // Line comments
            if (slash_comments && c == '/' && i + 1 < n && line[i + 1] == '/') {
                out.push_back({i, n - i, TokenKind::Comment});
                break;
            }
            // In shell, "#" only starts a comment at a word start (not in ${#x} or a#b)
            if (hash_comments && c == '#' &&
                (lang != Language::Shell || i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t' || line[i - 1] == ';')) {
                out.push_back({i, n - i, TokenKind::Comment});
                break;
            }
            // Inline block comment /* ... */
            if (slash_comments && c == '/' && i + 1 < n && line[i + 1] == '*') {
                size_t j = i + 2;
                while (j + 1 < n && !(line[j] == '*' && line[j + 1] == '/')) ++j;
                j = (j + 1 < n) ? j + 2 : n;
                out.push_back({i, j - i, TokenKind::Comment});
                i = j;
                continue;
            }

            // Rust lifetimes ('a, 'static) are not strings
            if (lang == Language::Rust && c == '\'' && i + 1 < n && line[i + 1] != '\\' &&
                (std::isalpha(static_cast<unsigned char>(line[i + 1])) || line[i + 1] == '_') &&
                !(i + 2 < n && line[i + 2] == '\'')) {
                size_t j = i + 2;
                while (j < n && (std::isalnum(static_cast<unsigned char>(line[j])) || line[j] == '_')) ++j;
                out.push_back({i, j - i, TokenKind::Type});
                i = j;
                continue;
            }

            // Strings ("...", '...', `...`)
            if (c == '"' || c == '\'' || (lang == Language::JsTs && c == '`')) {
                char quote = c;
                size_t j = i + 1;
                while (j < n) {
                    if (line[j] == '\\' && j + 1 < n) { j += 2; continue; }
                    if (line[j] == quote) { ++j; break; }
                    ++j;
                }
                // JSON object keys vs string values
                TokenKind tk = TokenKind::String;
                if (lang == Language::Json) {
                    size_t k = j;
                    while (k < n && line[k] == ' ') ++k;
                    if (k < n && line[k] == ':') tk = TokenKind::Type;
                }
                out.push_back({i, j - i, tk});
                i = j;
                continue;
            }

            // Numbers (hex, float, int)
            if (std::isdigit(static_cast<unsigned char>(c))) {
                size_t j = i + 1;
                while (j < n && (std::isalnum(static_cast<unsigned char>(line[j])) ||
                                 line[j] == '.' || line[j] == '_' ||
                                 (lang == Language::Cpp && line[j] == '\'' && j + 1 < n &&
                                  std::isxdigit(static_cast<unsigned char>(line[j + 1]))))) {
                    ++j;
                }
                out.push_back({i, j - i, TokenKind::Number});
                i = j;
                continue;
            }

            // Identifiers, keywords, types, function calls
            if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                size_t j = i + 1;
                while (j < n && (std::isalnum(static_cast<unsigned char>(line[j])) || line[j] == '_')) {
                    ++j;
                }
                std::string_view word = line.substr(i, j - i);
                TokenKind kind = classify_word(word, lang);
                if (kind == TokenKind::Plain) {
                    size_t k = j;
                    while (k < n && line[k] == ' ') ++k;
                    if (k < n && line[k] == '(') {
                        kind = TokenKind::Function;
                    } else if (word.size() >= 2 && std::isupper(static_cast<unsigned char>(word[0])) &&
                               has_lower(word)) {
                        kind = TokenKind::Type;
                    }
                }
                out.push_back({i, j - i, kind});
                i = j;
                continue;
            }

            // Operators / punctuation
            if (c == ':' || c == '=' || c == '+' || c == '-' || c == '*' || c == '/' ||
                c == '<' || c == '>' || c == '&' || c == '|' || c == '!' || c == '?') {
                out.push_back({i, 1, TokenKind::Operator});
                ++i;
                continue;
            }

            // Plain run. Non-ASCII bytes stay together so no character is ever cut in half.
            size_t j = i + 1;
            while (j < n && ((static_cast<unsigned char>(line[j]) & 0x80) || line[j] == ' ' || line[j] == '\t' || line[j] == '(' ||
                             line[j] == ')' || line[j] == '{' || line[j] == '}' ||
                             line[j] == '[' || line[j] == ']' || line[j] == ';' ||
                             line[j] == ',' || line[j] == '.')) {
                ++j;
            }
            out.push_back({i, j - i, TokenKind::Plain});
            i = j;
        }
        return out;
    }

private:
    static bool has_lower(std::string_view w) {
        for (char c : w) {
            if (std::islower(static_cast<unsigned char>(c))) return true;
        }
        return false;
    }

    static TokenKind classify_word(std::string_view w, Language lang) {
        static const std::unordered_set<std::string_view> cpp_kw = {
            "alignas", "alignof", "auto", "break", "case", "catch", "class", "co_await",
            "co_return", "co_yield", "concept", "const", "consteval", "constexpr", "constinit",
            "continue", "default", "delete", "do", "else", "enum", "explicit", "export",
            "extern", "false", "for", "friend", "goto", "if", "inline", "mutable", "namespace",
            "new", "noexcept", "nullptr", "operator", "override", "private", "protected",
            "public", "requires", "return", "sizeof", "static", "static_assert", "static_cast",
            "reinterpret_cast", "dynamic_cast", "const_cast", "struct", "switch", "template",
            "this", "throw", "true", "try", "typedef", "typename", "union", "using", "virtual",
            "volatile", "while", "final"
        };
        static const std::unordered_set<std::string_view> cpp_types = {
            "void", "bool", "char", "short", "int", "long", "float", "double", "unsigned",
            "signed", "size_t", "ssize_t", "ptrdiff_t", "int8_t", "int16_t", "int32_t",
            "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "string", "string_view",
            "vector", "optional", "variant", "span", "jthread", "stop_token", "unique_ptr",
            "shared_ptr", "std"
        };
        static const std::unordered_set<std::string_view> py_kw = {
            "and", "as", "assert", "async", "await", "break", "class", "continue", "def",
            "del", "elif", "else", "except", "False", "finally", "for", "from", "global",
            "if", "import", "in", "is", "lambda", "None", "nonlocal", "not", "or", "pass",
            "raise", "return", "True", "try", "while", "with", "yield", "match", "case"
        };
        static const std::unordered_set<std::string_view> js_kw = {
            "async", "await", "break", "case", "catch", "class", "const", "continue", "default",
            "delete", "do", "else", "enum", "export", "extends", "false", "finally", "for",
            "from", "function", "if", "implements", "import", "in", "instanceof", "interface",
            "let", "new", "null", "of", "private", "protected", "public", "readonly", "return",
            "static", "super", "switch", "this", "throw", "true", "try", "type", "typeof",
            "undefined", "var", "void", "while", "yield"
        };
        static const std::unordered_set<std::string_view> rs_kw = {
            "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else",
            "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match",
            "mod", "move", "mut", "pub", "ref", "return", "self", "Self", "static", "struct",
            "super", "trait", "true", "type", "unsafe", "use", "where", "while"
        };
        static const std::unordered_set<std::string_view> go_kw = {
            "break", "case", "chan", "const", "continue", "default", "defer", "else",
            "fallthrough", "for", "func", "go", "goto", "if", "import", "interface", "map",
            "package", "range", "return", "select", "struct", "switch", "type", "var",
            "true", "false", "nil"
        };
        static const std::unordered_set<std::string_view> json_kw = {"true", "false", "null"};
        static const std::unordered_set<std::string_view> sh_kw = {
            "if", "then", "else", "elif", "fi", "for", "in", "do", "done", "while", "case",
            "esac", "function", "return", "local", "export", "set", "unset", "echo"
        };
        static const std::unordered_set<std::string_view> cmake_kw = {
            "cmake_minimum_required", "project", "add_executable", "add_library", "set",
            "target_include_directories", "target_link_libraries", "target_compile_options",
            "find_package", "if", "else", "endif", "foreach", "endforeach", "option", "PRIVATE",
            "PUBLIC", "INTERFACE", "REQUIRED", "LANGUAGES", "CXX"
        };

        switch (lang) {
            case Language::Cpp:
                if (cpp_kw.count(w)) return TokenKind::Keyword;
                if (cpp_types.count(w)) return TokenKind::Type;
                return TokenKind::Plain;
            case Language::Python:
                return py_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::JsTs:
                return js_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::Rust:
                return rs_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::Go:
                return go_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::Json:
                return json_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::Shell:
                return sh_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            case Language::CMake:
                return cmake_kw.count(w) ? TokenKind::Keyword : TokenKind::Plain;
            default:
                return TokenKind::Plain;
        }
    }
};

// Represents an emphasized changed byte range [start, end) inside a single diff line
struct ByteRange {
    size_t start = 0;
    size_t end = 0;
};

// Computes fast intra-line word-diff highlight ranges for a paired (deleted, added) line pair.
// Highlights the exact changed middle span (delta/GitHub style) while avoiding noisy
// highlighting when two lines are completely unrelated.
inline std::pair<ByteRange, ByteRange> compute_word_diff(std::string_view old_s, std::string_view new_s) {
    if (old_s.empty() || new_s.empty()) return {{}, {}};

    // Non-ASCII bytes count as word characters, so a range never cuts through one
    auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || (static_cast<unsigned char>(c) & 0x80);
    };
    const size_t min_len = std::min(old_s.size(), new_s.size());

    size_t pref = 0;
    while (pref < min_len && old_s[pref] == new_s[pref]) ++pref;
    // Move back to the start of a word when the change begins inside one
    auto inside_word = [&](size_t at) {
        return at > 0 && is_word(old_s[at - 1]) &&
               ((at < old_s.size() && is_word(old_s[at])) || (at < new_s.size() && is_word(new_s[at])));
    };
    if (pref < old_s.size() || pref < new_s.size())
        while (inside_word(pref)) --pref;

    size_t suff = 0;
    while (suff < min_len - pref && old_s[old_s.size() - 1 - suff] == new_s[new_s.size() - 1 - suff]) ++suff;
    // Same for the end of the change
    while (suff > 0) {
        size_t oe = old_s.size() - suff, ne = new_s.size() - suff;
        bool cut = is_word(old_s[oe]) && ((oe > pref && is_word(old_s[oe - 1])) || (ne > pref && is_word(new_s[ne - 1])));
        if (!cut) break;
        --suff;
    }

    size_t common = pref + suff;
    size_t max_len = std::max(old_s.size(), new_s.size());
    // Skip word-diff highlight if lines share < 30% similarity (completely rewritten lines)
    if (max_len == 0 || (common * 100 / max_len) < 30) {
        return {{}, {}};
    }

    return {
        {pref, old_s.size() - suff},
        {pref, new_s.size() - suff}
    };
}

} // namespace diff

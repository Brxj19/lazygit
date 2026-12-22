#pragma once

#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

// Minimal test registry, so the project keeps having no dependencies.
namespace t {

struct Case { std::string name; std::function<void()> fn; };
inline std::vector<Case>& cases() { static std::vector<Case> c; return c; }
inline int failures = 0;

struct Register {
    Register(const char* name, std::function<void()> fn) { cases().push_back({name, std::move(fn)}); }
};

template <class T> std::string show(const T& v) {
    std::ostringstream ss;
    ss << std::boolalpha << v;
    std::string out;
    for (char c : ss.str()) {
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

inline void fail(const char* file, int line, const std::string& what) {
    ++failures;
    std::cout << "    " << file << ":" << line << ": " << what << "\n";
}

} // namespace t

#define T_CAT2(a, b) a##b
#define T_CAT(a, b) T_CAT2(a, b)
#define TEST(name) \
    static void T_CAT(test_, __LINE__)(); \
    static t::Register T_CAT(reg_, __LINE__)(name, T_CAT(test_, __LINE__)); \
    static void T_CAT(test_, __LINE__)()
#define CHECK(c) do { if (!(c)) t::fail(__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) do { auto va = (a); auto vb = (b); \
    if (!(va == vb)) t::fail(__FILE__, __LINE__, std::string(#a) + "\n        got  " + t::show(va) + "\n        want " + t::show(vb)); } while (0)
#define CHECK_OK(op) do { auto r_ = (op); if (!r_.ok) t::fail(__FILE__, __LINE__, std::string(#op) + ": " + r_.message); } while (0)

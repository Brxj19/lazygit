// Keyboard and mouse input, drawing, highlighting, background worker, file watcher.
#include "check.hpp"
#include "diff/highlighter.hpp"
#include "git/watcher.hpp"
#include "git/worker.hpp"
#include "term/canvas.hpp"
#include "term/input.hpp"
#include "ui/fuzzy.hpp"

#include <chrono>
#include <fstream>
#include <random>
#include <thread>

using namespace term;
namespace fs = std::filesystem;

namespace {

std::string describe(const std::vector<Event>& evs) {
    std::string out;
    for (const auto& e : evs) {
        if (!out.empty()) out += ' ';
        if (auto* k = std::get_if<KeyEvent>(&e)) {
            if (k->ctrl) out += "C-";
            if (k->alt) out += "A-";
            if (k->shift) out += "S-";
            if (k->is(SpecialKey::Escape)) out += "Esc";
            else if (k->is(SpecialKey::Enter)) out += "Enter";
            else if (k->is(SpecialKey::Tab)) out += "Tab";
            else if (k->is(SpecialKey::Backspace)) out += "Bksp";
            else if (k->is(SpecialKey::Up)) out += "Up";
            else if (k->is(SpecialKey::PageDown)) out += "PgDn";
            else if (k->is(SpecialKey::Home)) out += "Home";
            else if (k->code <= 0x10FFFF) append_utf8(out, k->code);
            else out += "?";
        } else if (auto* m = std::get_if<MouseEvent>(&e)) {
            const char* names[] = {"move", "down", "up", "wheelup", "wheeldown"};
            out += std::string(names[static_cast<int>(m->kind)]) + "@" + std::to_string(m->x) + "," + std::to_string(m->y);
        } else if (auto* p = std::get_if<PasteEvent>(&e)) {
            out += "paste[" + p->text + "]";
        }
    }
    return out;
}

std::string keys(std::string_view bytes) {
    // Every way of splitting the input must give the same events
    std::string whole;
    for (size_t chunk : {bytes.size(), size_t{1}, size_t{2}, size_t{3}}) {
        InputParser p;
        std::vector<Event> evs;
        for (size_t i = 0; i < bytes.size(); i += chunk) p.feed(bytes.substr(i, chunk), evs);
        p.flush(evs);
        std::string d = describe(evs);
        if (chunk == bytes.size()) whole = d;
        else CHECK_EQ(d, whole);
    }
    return whole;
}

std::string row(const Canvas& c, int y) {
    std::string s;
    for (int x = 0; x < c.width(); ++x)
        if (c.at(x, y).width) s.append(c.at(x, y).utf8, c.at(x, y).len);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

} // namespace

TEST("keys: plain, unicode, control, alt, lone escape") {
    CHECK_EQ(keys("ab"), std::string("a b"));
    CHECK_EQ(keys("\xc3\xa9\xe6\xbc\xa2\xf0\x9f\x98\x80"), std::string("\xc3\xa9 \xe6\xbc\xa2 \xf0\x9f\x98\x80"));
    CHECK_EQ(keys("\x03\r\t\x7f"), std::string("C-c Enter Tab Bksp"));
    CHECK_EQ(keys("\x1b"), std::string("Esc"));
    CHECK_EQ(keys("\x1b\x1b"), std::string("Esc Esc"));
    CHECK_EQ(keys("\x1bx"), std::string("A-x"));
    CHECK_EQ(keys("\xff" "a"), std::string("a"));
}

TEST("keys: sequences, including unknown ones, never leak letters") {
    CHECK_EQ(keys("\x1b[A\x1bOA\x1b[1;2A"), std::string("Up Up S-Up"));
    CHECK_EQ(keys("\x1b[6~\x1b[1~\x1b[H"), std::string("PgDn Home Home"));
    CHECK_EQ(keys("\x1b[27u\x1b[99;5u\x1b[97:65;2:1u"), std::string("Esc C-c S-a"));
    CHECK_EQ(keys("\x1b[57399u\x1b[57414u"), std::string("0 Enter"));
    CHECK_EQ(keys("\x1b[?1;2c\x1b[15~\x1b[[Ax\x1bOPy\x1b[57441u"), std::string("x y"));
}

TEST("mouse: press, release, wheel; horizontal wheel ignored") {
    CHECK_EQ(keys("\x1b[<0;3;4M\x1b[<0;3;4m\x1b[<35;1;1M"), std::string("down@2,3 up@2,3 move@0,0"));
    CHECK_EQ(keys("\x1b[<64;1;1M\x1b[<65;1;1M\x1b[<66;1;1M"), std::string("wheelup@0,0 wheeldown@0,0"));
}

TEST("paste arrives as one event") {
    CHECK_EQ(keys("a\x1b[200~x\r\nq \x1b[A \xc3\xa9\x1b[201~b"), std::string("a paste[x\nq \x1b[A \xc3\xa9] b"));
}

TEST("random bytes never crash the parser") {
    std::mt19937 rng(3);
    for (int i = 0; i < 20000; ++i) {
        std::string s;
        for (int n = static_cast<int>(rng() % 12); n >= 0; --n)
            s += rng() % 3 ? "\x1b[<;0129~MuA:?O\xc3\xa9"[rng() % 17] : static_cast<char>(rng());
        InputParser p;
        std::vector<Event> evs;
        p.feed(s, evs);
        p.flush(evs);
        CHECK(!p.pending());
    }
}

TEST("text widths and editing") {
    CHECK_EQ(Canvas::utf8_cols("a\xc3\xa9"), 2);
    CHECK_EQ(Canvas::utf8_cols("\xe6\xbc\xa2\xe5\xad\x97"), 4);
    CHECK_EQ(Canvas::utf8_cols("e\xcc\x81"), 1);
    CHECK_EQ(Canvas::utf8_cols("\x1b\x07"), 0);
    std::string s = "a\xe6\xbc\xa2";
    pop_back_utf8(s);
    CHECK_EQ(s, std::string("a"));
}

TEST("canvas: wide characters, control bytes, invalid bytes, clipping") {
    Canvas c;
    c.resize(10, 1);
    const Rgba fg = Rgba::hex(0xffffff);
    auto draw = [&](auto fn) { c.clear(Rgba::hex(0)); fn(); return row(c, 0); };
    CHECK_EQ(draw([&] { c.draw_text(0, 0, "\xe6\xbc\xa2x", fg); }), std::string("\xe6\xbc\xa2x"));
    CHECK_EQ(draw([&] { c.draw_text(0, 0, "\xe6\xbc\xa2x", fg); c.draw_text(1, 0, "y", fg); }), std::string(" yx"));
    CHECK_EQ(draw([&] { c.draw_text(0, 0, "a\x1b[31m\x9b" "b", fg); }), std::string("a[31m\xef\xbf\xbd" "b"));
    CHECK_EQ(draw([&] { c.draw_text(9, 0, "\xe6\xbc\xa2", fg); }), std::string(""));
    CHECK_EQ(draw([&] { c.draw_text_clipped(0, 0, 4, "abcdef", fg); }), std::string("abc\xe2\x80\xa6"));
    CHECK_EQ(draw([&] { c.draw_input(0, 0, 4, "abcdef", true, fg); }), std::string("def\xe2\x96\x8f"));
    CHECK_EQ(draw([&] { c.draw_text(0, 0, "e\xcc\x81z", fg); }), std::string("e\xcc\x81z"));
}

TEST("random drawing keeps wide characters whole") {
    std::mt19937 rng(5);
    Canvas c;
    c.resize(12, 3);
    const char* texts[] = {"a", "\xe6\xbc\xa2", "ab\xe6\xbc\xa2" "c", "\xf0\x9f\x98\x80\xcc\x81", "\t"};
    for (int i = 0; i < 20000; ++i) {
        int x = static_cast<int>(rng() % 16) - 2, y = static_cast<int>(rng() % 5) - 1;
        c.set_clip({static_cast<int>(rng() % 4), 0, static_cast<int>(rng() % 12), 3});
        if (rng() % 3) c.draw_text(x, y, texts[rng() % 5], Rgba::hex(1));
        else c.fill_rect({x, y, static_cast<int>(rng() % 5), 1}, Rgba::hex(2));
        c.reset_clip();
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 12; ++k) {
                bool lead = c.at(k, r).width == 2, tail = c.at(k, r).width == 0;
                if (lead) CHECK(k + 1 < 12 && c.at(k + 1, r).width == 0);
                if (tail) CHECK(k > 0 && c.at(k - 1, r).width == 2);
            }
    }
}

TEST("highlighter tokens cover the line and never cut a character") {
    using diff::Language;
    const std::string lines[] = {"x = \"caf\xc3\xa9\" # \xe6\xbc\xa2", "\xc3\xa9t\xc3\xa9 = \xe6\xbc\xa2\xe5\xad\x97;", "fn f<'a>(x: &'a str) -> char { 'x' }",
                                 "echo ${#v} a#b # c", "1'000 + 0x1F'FF", "/* \xe2\x82\xac", "", "\t#include <a>"};
    for (int l = 0; l <= static_cast<int>(Language::CMake); ++l) {
        for (const auto& s : lines) {
            size_t at = 0;
            for (const auto& t : diff::SyntaxHighlighter::highlight_line(s, static_cast<Language>(l))) {
                CHECK_EQ(t.start, at);
                CHECK(t.len > 0 && (static_cast<unsigned char>(s[t.start]) & 0xC0) != 0x80);
                at = t.start + t.len;
            }
            CHECK_EQ(at, s.size());
        }
    }
    auto shell = diff::SyntaxHighlighter::highlight_line("a#b", Language::Shell);
    for (auto& t : shell) CHECK(t.kind != diff::TokenKind::Comment);
}

TEST("word diff marks whole words and whole characters") {
    auto part = [](std::string a, std::string b) {
        auto [x, y] = diff::compute_word_diff(a, b);
        return a.substr(x.start, x.end - x.start) + "|" + b.substr(y.start, y.end - y.start);
    };
    CHECK_EQ(part("return old_name + 1;", "return new_name + 1;"), std::string("old_name|new_name"));
    CHECK_EQ(part("say caf\xc3\xa9 now", "say caf\xc3\xa8 now"), std::string("caf\xc3\xa9|caf\xc3\xa8"));
    CHECK_EQ(part("call(a, b);", "call(a, b, c);"), std::string("|, c"));
    CHECK_EQ(part("abc", "xyz"), std::string("|"));
}

TEST("processes: large input and output, missing program, cancel") {
    std::string big(3'000'000, 'x');
    git::ProcOptions o;
    o.input = big;
    CHECK_EQ(git::Process::run({"cat"}, o).out.size(), big.size());
    CHECK(git::Process::run({"true"}, o).ok()); // Ignores its input
    CHECK(!git::Process::run({"gitforge-no-such-program"}).ok());
    git::CancelToken token;
    git::ProcOptions c;
    c.cancel = &token;
    std::thread later([&] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); token.cancel(); });
    auto t0 = std::chrono::steady_clock::now();
    CHECK(!git::Process::run({"sleep", "20"}, c).ok());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    later.join();
    // A background child that keeps the pipe open must not block us
    t0 = std::chrono::steady_clock::now();
    CHECK(git::Process::run({"sh", "-c", "sleep 8 & echo hi"}).ok());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
}

TEST("worker: an operation delivers result, snapshot, then settles") {
    std::string tmpl = (fs::temp_directory_path() / "gitforge-test-XXXXXX").string();
    fs::path dir = ::mkdtemp(tmpl.data());
    git::Process::run({"git", "init", "-q", dir.string()});
    std::ofstream(dir / "a") << "1\n";
    std::string order;
    {
        git::GitWorker w([] {});
        w.request_op(dir.string(), git::OpKind::Generic, [&](git::CancelToken*) {
            return git::OpOutcome{git::RepoLoader::stage_file(dir.string(), git::RepoLoader::load(dir.string()).files.at(0))};
        });
        for (int i = 0; i < 500 && order.find('S') == std::string::npos; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            for (auto& e : w.drain_events()) {
                if (auto* f = std::get_if<git::OpFinishedEvent>(&e)) order += f->outcome.result.ok ? 'f' : '!';
                if (auto* s = std::get_if<git::SnapshotReadyEvent>(&e)) order += s->snapshot.files.at(0).staged ? 's' : '!';
                if (std::holds_alternative<git::OpSettledEvent>(e)) order += 'S';
            }
        }
    }
    CHECK_EQ(order, std::string("fsS"));
    fs::remove_all(dir);
}

TEST("watcher reports edits in nested folders and stops cleanly") {
    if (!git::RepoWatcher::supported()) return;
    std::string tmpl = (fs::temp_directory_path() / "gitforge-test-XXXXXX").string();
    fs::path dir = fs::canonical(::mkdtemp(tmpl.data()));
    fs::create_directories(dir / "src/deep");
    std::ofstream(dir / "src/deep/f") << "1\n";
    std::this_thread::sleep_for(std::chrono::seconds(1));
    std::atomic<int> hits{0};
    git::RepoWatcher w;
    w.start({dir.string()}, [&] { ++hits; });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    hits = 0;
    std::ofstream(dir / "src/deep/f", std::ios::app) << "2\n"; // In-place edit
    for (int i = 0; i < 100 && hits == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(hits > 0);
    w.stop();
    hits = 0;
    std::ofstream(dir / "src/deep/f", std::ios::app) << "3\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    CHECK_EQ(hits.load(), 0);
    fs::remove_all(dir);
}

TEST("search ranks real matches before scattered letters") {
    std::vector<std::vector<std::string_view>> items = {
        {"Fetch All Remotes", "Remote"}, {"Switch Theme", "Theme"}, {"feature/main-menu"}, {"main"}};
    CHECK_EQ(ui::fuzzy_filter(items, "theme").at(0), 1);
    CHECK_EQ(ui::fuzzy_filter(items, "main").at(0), 3);
    CHECK_EQ(ui::fuzzy_filter(items, "FAR").at(0), 0);
    CHECK_EQ(ui::fuzzy_filter(items, "").size(), size_t{4});
    CHECK(ui::fuzzy_filter(items, "zzz").empty());
}

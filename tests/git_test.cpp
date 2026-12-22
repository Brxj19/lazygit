// Runs every Git operation of the app against real throwaway repositories.
#include "check.hpp"
#include "git/repo_loader.hpp"

#include <cstdlib>
#include <random>

using namespace git;
using R = RepoLoader;
namespace fs = std::filesystem;

namespace {

struct Repo {
    fs::path dir;

    Repo() {
        std::string tmpl = (fs::temp_directory_path() / "gitforge-test-XXXXXX").string();
        dir = fs::canonical(::mkdtemp(tmpl.data()));
        init(dir);
    }
    ~Repo() { std::error_code ec; fs::remove_all(dir, ec); }

    static void init(const fs::path& d) {
        fs::create_directories(d);
        run(d, {"init", "-q"});
        run(d, {"symbolic-ref", "HEAD", "refs/heads/main"});
        for (auto [k, v] : std::vector<std::pair<std::string, std::string>>{
                 {"user.name", "T"}, {"user.email", "t@example.com"}, {"commit.gpgsign", "false"},
                 {"core.autocrlf", "false"}, {"merge.conflictStyle", "merge"}})
            run(d, {"config", k, v});
    }

    static std::string run(const fs::path& d, std::vector<std::string> args) {
        args.insert(args.begin(), {"git", "-C", d.string()});
        ProcOptions o;
        o.merge_stderr = true;
        return Process::run(args, o).out;
    }
    std::string g(std::vector<std::string> args) const { return run(dir, std::move(args)); }
    std::string root() const { return dir.string(); }

    void put(const std::string& p, const std::string& s) const {
        fs::create_directories((dir / p).parent_path());
        std::ofstream(dir / p, std::ios::binary) << s;
    }
    std::string get(const std::string& p) const {
        std::string s;
        return ConflictDocument::read_file((dir / p).string(), s) ? s : "<missing>";
    }
    std::string index(const std::string& p) const {
        auto r = Process::run({"git", "-C", root(), "cat-file", "blob", ":" + p});
        return r.ok() ? r.out : "<missing>";
    }
    void commit(const std::string& msg = "c") const { g({"add", "-A"}); g({"commit", "-q", "-m", msg}); }
    std::string log() const { return g({"log", "--format=%s"}); }

    FileChange file(const std::string& p) const {
        for (auto& f : R::load(root()).files) {
            if (f.path != p) continue;
            if (f.preview_pending) R::load_untracked_preview(root(), f);
            return f;
        }
        t::fail(__FILE__, __LINE__, "not in status: " + p);
        return {};
    }
    // Makes a conflict in `x`: ours on main, theirs on branch o
    void conflict(const std::string& base, const std::string& ours, const std::string& theirs) const {
        put("x", base); commit("base");
        g({"checkout", "-q", "-b", "o"}); put("x", theirs); commit("theirs");
        g({"checkout", "-q", "main"}); put("x", ours); commit("ours");
        g({"merge", "o"});
    }
};

int line_of(const FileChange& f, DiffLine::Kind k, const std::string& text, bool staged = false) {
    for (size_t i = 0; i < f.lines.size(); ++i) {
        const auto& l = f.lines[i];
        if (l.kind == k && l.text == text && f.hunks[static_cast<size_t>(l.hunk_index)].staged == staged)
            return static_cast<int>(i);
    }
    return -1;
}

constexpr auto Add = DiffLine::Kind::Add;
constexpr auto Del = DiffLine::Kind::Del;

} // namespace

// ───────────── Loading ─────────────

TEST("a directory that is not a repository reports an error, never demo data") {
    Repo r;
    fs::path plain = r.dir.parent_path() / (r.dir.filename().string() + "-plain");
    fs::create_directories(plain);
    auto s = R::load(plain.string());
    CHECK(!s.error.empty());
    CHECK(s.files.empty() && s.commits.empty());
    CHECK(!R::load((plain / "nope").string()).error.empty());
    fs::remove_all(plain);
}

TEST("odd file names load with their diffs") {
    Repo r;
    std::vector<std::string> names = {"caf\xc3\xa9 x.txt", "a b/c b/d.txt", "q\"uote.txt", "tab\there.txt",
                                      "star*.txt", "back\\slash", "-dash", ":(top)x", "new\nline"};
    for (auto& n : names) r.put(n, "1\n");
    r.commit();
    for (auto& n : names) r.put(n, "2\n");
    CHECK_EQ(R::load(r.root()).files.size(), names.size());
    for (auto& n : names) {
        auto f = r.file(n);
        CHECK_EQ(f.additions, 1);
        CHECK_OK(R::stage_hunk(r.root(), f, 0));
        CHECK_EQ(r.index(n), std::string("2\n"));
        CHECK_OK(R::unstage_file(r.root(), r.file(n)));
        CHECK_OK(R::stage_file(r.root(), r.file(n)));
        CHECK_OK(R::unstage_file(r.root(), r.file(n)));
        auto [res, rec] = R::discard_file(r.root(), r.file(n));
        CHECK_OK(res);
        CHECK_EQ(r.get(n), std::string("1\n"));
        CHECK_OK(R::undo_discard(r.root(), *rec));
        CHECK_EQ(r.get(n), std::string("2\n"));
    }
}

TEST("every changed file is listed") {
    Repo r; r.put("a", "1\n"); r.commit();
    for (int i = 0; i < 250; ++i) r.put("u" + std::to_string(i), "x\n");
    CHECK_EQ(R::load(r.root()).files.size(), size_t{250});
}

TEST("user diff configuration does not break parsing") {
    for (auto [k, v] : std::vector<std::pair<std::string, std::string>>{
             {"diff.noprefix", "true"}, {"diff.mnemonicPrefix", "true"}, {"color.ui", "always"},
             {"diff.context", "0"}, {"diff.external", "false"}, {"diff.renames", "copies"},
             {"status.renames", "false"}, {"log.showSignature", "true"}, {"core.abbrev", "40"}}) {
        Repo r; r.put("d/a", "1\n2\n3\n"); r.commit();
        r.g({"config", k, v});
        r.put("d/a", "1\nX\n3\n");
        auto f = r.file("d/a");
        CHECK_EQ(f.additions, 1);
        CHECK_EQ(f.lines.size(), size_t{5});
        CHECK_OK(R::stage_hunk(r.root(), f, 0));
        CHECK_EQ(R::load(r.root()).commits.size(), size_t{1});
    }
}

TEST("untracked previews: long lines, binary, empty, symlink, large") {
    Repo r;
    r.put("long", std::string(5000, 'x') + "\nb\n");
    r.put("bin", std::string("a\0b", 3));
    r.put("empty", "");
    r.put("big", std::string(600000, 'y') + "\n");
    fs::create_symlink("/nowhere", r.dir / "link");
    CHECK_EQ(r.file("long").additions, 2);
    CHECK_EQ(r.file("bin").additions, 0);
    CHECK_EQ(r.file("empty").lines.size(), size_t{1});
    CHECK_EQ(r.file("link").additions, 0);
    CHECK(!r.file("big").lines.empty());
    for (auto n : {"long", "bin", "empty", "link", "big"}) CHECK_OK(R::stage_file(r.root(), r.file(n)));
}

TEST("history: merges, multiple files, root commit, detached head") {
    Repo r; r.put("a.cpp", "int a;\n"); r.put("b.py", "x = 1\n"); r.commit("root");
    r.g({"checkout", "-q", "-b", "o"}); r.put("c", "1\n"); r.commit("side");
    r.g({"checkout", "-q", "main"}); r.put("d", "1\n"); r.commit("main2");
    r.g({"merge", "-q", "--no-ff", "-m", "merged", "o"});
    auto s = R::load(r.root());
    CHECK_EQ(s.commits.size(), size_t{4});
    CHECK(s.commits[0].is_merge);
    auto m = R::load_commit_diff(r.root(), s.commits[0].full_hash);
    CHECK_EQ(m.lines[0].text, std::string("c  +1 -0"));
    auto root = R::load_commit_diff(r.root(), s.commits[3].full_hash);
    int headers = 0;
    bool py = false;
    for (auto& l : root.lines) {
        headers += l.kind == DiffLine::Kind::FileHeader;
        py |= l.lang == diff::Language::Python;
    }
    CHECK_EQ(headers, 2);
    CHECK(py);
    r.g({"checkout", "-q", "--detach"});
    CHECK(R::load(r.root()).detached);
}

TEST("repository without commits") {
    Repo r; r.put("a", "1\n2\n");
    auto s = R::load(r.root());
    CHECK_EQ(s.branch, std::string("main"));
    CHECK(s.commits.empty() && s.error.empty());
    CHECK_OK(R::stage_file(r.root(), r.file("a")));
    CHECK_OK(R::unstage_file(r.root(), r.file("a")));
    CHECK_EQ(r.file("a").status, '?');
    CHECK(!R::commit(r.root(), "x", "").ok);
    CHECK_OK(R::stage_file(r.root(), r.file("a")));
    CHECK_OK(R::commit(r.root(), "first", ""));
    CHECK_EQ(r.log(), std::string("first\n"));
}

TEST("linked worktrees report merge state") {
    Repo r; r.conflict("a\n", "b\n", "c\n");
    r.g({"merge", "--abort"});
    fs::path wt = r.dir / "wt";
    r.g({"worktree", "add", "-q", "-b", "w", wt.string()});
    Repo::run(wt, {"merge", "o"});
    CHECK(R::load(wt.string()).in_progress == InProgress::Merge);
    CHECK_OK(R::abort_operation(wt.string()));
}

// ───────────── Staging ─────────────

TEST("hunk with a removed '-- ' line and '++ ' additions") {
    Repo r; r.put("q.sql", "a\n-- old\nb\nc\n"); r.commit();
    r.put("q.sql", "a\nb\n++ C\n");
    auto f = r.file("q.sql");
    CHECK_EQ(f.deletions, 2);
    CHECK_OK(R::stage_hunk(r.root(), f, 0));
    CHECK_EQ(r.index("q.sql"), r.get("q.sql"));
    CHECK_OK(R::stage_hunk(r.root(), r.file("q.sql"), 0));
    CHECK_EQ(r.index("q.sql"), std::string("a\n-- old\nb\nc\n"));
}

TEST("CRLF hunks and lines stay CRLF") {
    Repo r; r.put("x", "a\r\nb\r\nc\r\n"); r.commit();
    r.put("x", "a\r\nB\r\nc\r\nd\r\n");
    auto f = r.file("x");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Add, "d")));
    CHECK_EQ(r.index("x"), std::string("a\r\nb\r\nc\r\nd\r\n"));
    CHECK_OK(R::stage_hunk(r.root(), r.file("x"), 1));
    CHECK_EQ(r.index("x"), r.get("x"));
}

TEST("lines next to a missing final newline") {
    Repo r; r.put("x", "a\nb"); r.commit();
    r.put("x", "a\nb\nc");
    auto f = r.file("x");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Add, "c")));
    CHECK_EQ(r.index("x"), std::string("a\nb\nc"));
}

TEST("untracked file: stage one line, then unstage it") {
    Repo r; r.put("z", "1\n"); r.commit();
    r.put("n", "one\ntwo\nthree\n");
    auto f = r.file("n");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Add, "two")));
    CHECK_EQ(r.index("n"), std::string("two\n"));
    CHECK_EQ(r.get("n"), std::string("one\ntwo\nthree\n"));
    f = r.file("n");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Add, "two", true)));
    CHECK_EQ(r.file("n").status, '?');
}

TEST("untracked CRLF file with autocrlf stages normalized lines") {
    Repo r; r.put("z", "1\n"); r.commit();
    r.g({"config", "core.autocrlf", "true"});
    r.put("n", "one\r\ntwo\r\n");
    auto f = r.file("n");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Add, "two")));
    CHECK_EQ(r.index("n"), std::string("two\n"));
}

TEST("deleted file: stage and unstage by hunk and by line") {
    Repo r; r.put("x", "a\nb\n"); r.commit();
    fs::remove(r.dir / "x");
    auto f = r.file("x");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Del, "a")));
    CHECK_EQ(r.index("x"), std::string("b\n"));
    f = r.file("x");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Del, "b")));
    CHECK_EQ(r.index("x"), std::string("<missing>"));
    f = r.file("x");
    CHECK_OK(R::stage_line(r.root(), f, line_of(f, Del, "b", true)));
    CHECK_EQ(r.index("x"), std::string("b\n"));
    CHECK_OK(R::unstage_file(r.root(), r.file("x")));
    CHECK_OK(R::stage_hunk(r.root(), r.file("x"), 0));
    CHECK_EQ(r.index("x"), std::string("<missing>"));
    CHECK_OK(R::stage_hunk(r.root(), r.file("x"), 0));
    CHECK_EQ(r.index("x"), std::string("a\nb\n"));
}

TEST("unstaging a rename restores both names") {
    Repo r; r.put("old", "1\n2\n3\n4\n5\n"); r.commit();
    r.g({"mv", "old", "new"});
    auto f = r.file("new");
    CHECK_EQ(f.old_path, std::string("old"));
    CHECK_OK(R::unstage_file(r.root(), f));
    CHECK(r.g({"diff", "--cached", "--name-only"}).empty());
}

TEST("partial staging keeps the executable bit") {
    Repo r; r.put("s.sh", "a\nb\n");
    fs::permissions(r.dir / "s.sh", fs::perms::owner_all);
    r.commit(); r.put("s.sh", "a\nB\n");
    CHECK_OK(R::stage_hunk(r.root(), r.file("s.sh"), 0));
    CHECK_EQ(r.g({"ls-files", "-s", "s.sh"}).substr(0, 6), std::string("100755"));
}

TEST("a stale view never stages wrong content") {
    Repo r; r.put("x", "a\nb\nc\n"); r.commit(); r.put("x", "a\nB\nc\n");
    auto f = r.file("x");
    r.put("x", "q\nw\ne\n"); r.g({"add", "x"});
    CHECK(!R::stage_hunk(r.root(), f, 0).ok);
    CHECK_EQ(r.index("x"), std::string("q\nw\ne\n"));
}

// Staging line by line must reach the file, and unstaging line by line must reach HEAD
static void random_line_staging(unsigned seed) {
    std::mt19937 rng(seed);
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    for (int round = 0; round < 5; ++round) {
        Repo r;
        const std::string eol = round % 3 == 0 ? "\r\n" : "\n";
        std::vector<std::string> v;
        for (int i = 0, n = 1 + pick(25); i < n; ++i) v.push_back(std::string(1, static_cast<char>('a' + pick(4))));
        auto text = [&] {
            std::string s;
            for (size_t i = 0; i < v.size(); ++i) s += v[i] + (i + 1 < v.size() || pick(3) ? eol : "");
            return s;
        };
        std::string before = text();
        r.put("f", before); r.put("keep", "k"); r.commit();
        for (int e = 0, n = 1 + pick(6); e < n; ++e) {
            size_t at = static_cast<size_t>(pick(static_cast<int>(v.size()) + 1));
            if (pick(2) || at >= v.size()) v.insert(v.begin() + static_cast<long>(at), "new" + std::to_string(pick(3)));
            else if (v.size() > 1) v.erase(v.begin() + static_cast<long>(at));
        }
        std::string after = text();
        r.put("f", after);
        for (bool unstage : {false, true}) {
            int guard = 0;
            for (; guard < 100; ++guard) {
                FileChange f;
                for (auto& c : R::load(r.root()).files) if (c.path == "f") f = c;
                std::vector<int> todo;
                for (size_t i = 0; i < f.lines.size(); ++i)
                    if (f.lines[i].is_change() && f.hunks[static_cast<size_t>(f.lines[i].hunk_index)].staged == unstage)
                        todo.push_back(static_cast<int>(i));
                if (todo.empty()) break;
                CHECK_OK(R::stage_line(r.root(), f, todo[static_cast<size_t>(pick(static_cast<int>(todo.size())))]));
            }
            CHECK(guard < 100);
            CHECK_EQ(r.index("f"), unstage ? before : after);
        }
        CHECK_EQ(r.get("f"), after);
    }
}

TEST("random edits, line by line (1)") { random_line_staging(1); }
TEST("random edits, line by line (2)") { random_line_staging(2); }
TEST("random edits, line by line (3)") { random_line_staging(3); }
TEST("random edits, line by line (4)") { random_line_staging(4); }
TEST("random edits, line by line (5)") { random_line_staging(5); }

// ───────────── Discard & undo ─────────────

TEST("discarding an untracked file can be undone") {
    Repo r; r.put("a", "1\n"); r.commit();
    r.put("dir/new", std::string("pre\0cious\r\n", 11));
    fs::permissions(r.dir / "dir/new", fs::perms::owner_all);
    auto [res, rec] = R::discard_file(r.root(), r.file("dir/new"));
    CHECK_OK(res);
    CHECK_EQ(r.get("dir/new"), std::string("<missing>"));
    fs::remove(r.dir / "dir");
    CHECK_OK(R::undo_discard(r.root(), *rec));
    CHECK_EQ(r.get("dir/new"), std::string("pre\0cious\r\n", 11));
    CHECK((fs::status(r.dir / "dir/new").permissions() & fs::perms::owner_exec) != fs::perms::none);
}

TEST("undo touches only the discarded file") {
    Repo r; r.put("a", "1\n"); r.put("b", "1\n"); r.commit();
    r.put("a", "A\n"); r.put("b", "B\n");
    auto [res, rec] = R::discard_file(r.root(), r.file("a"));
    CHECK_OK(res);
    r.put("b", "B2\n");
    CHECK_OK(R::undo_discard(r.root(), *rec));
    CHECK_EQ(r.get("a"), std::string("A\n"));
    CHECK_EQ(r.get("b"), std::string("B2\n"));
}

TEST("discard keeps staged changes, and restores deletions and symlinks") {
    Repo r; r.put("a", "1\n"); r.put("d", "1\n"); fs::create_symlink("a", r.dir / "l"); r.commit();
    r.put("a", "2\n"); r.g({"add", "a"}); r.put("a", "3\n");
    auto [r1, c1] = R::discard_file(r.root(), r.file("a"));
    CHECK_EQ(r.get("a"), std::string("2\n"));
    CHECK_OK(R::undo_discard(r.root(), *c1));
    CHECK_EQ(r.get("a"), std::string("3\n"));
    CHECK_EQ(r.index("a"), std::string("2\n"));

    fs::remove(r.dir / "d");
    auto [r2, c2] = R::discard_file(r.root(), r.file("d"));
    CHECK_EQ(r.get("d"), std::string("1\n"));
    CHECK_OK(R::undo_discard(r.root(), *c2));
    CHECK_EQ(r.get("d"), std::string("<missing>"));

    fs::remove(r.dir / "l"); fs::create_symlink("elsewhere", r.dir / "l");
    auto [r3, c3] = R::discard_file(r.root(), r.file("l"));
    CHECK_EQ(fs::read_symlink(r.dir / "l").string(), std::string("a"));
    CHECK_OK(R::undo_discard(r.root(), *c3));
    CHECK_EQ(fs::read_symlink(r.dir / "l").string(), std::string("elsewhere"));
}

TEST("undo refuses to overwrite newer edits") {
    Repo r; r.put("a", "1\n"); r.commit(); r.put("a", "2\n");
    auto [res, rec] = R::discard_file(r.root(), r.file("a"));
    r.put("a", "newer\n");
    CHECK(!R::undo_discard(r.root(), *rec).ok);
    CHECK_EQ(r.get("a"), std::string("newer\n"));
}

// ───────────── Conflicts ─────────────

TEST("conflict choices write exact content") {
    for (auto [choice, want] : std::vector<std::pair<ConflictChoice, std::string>>{
             {ConflictChoice::Ours, "a\r\nM\r\nc"}, {ConflictChoice::Theirs, "a\r\nO\r\nc"},
             {ConflictChoice::Both, "a\r\nM\r\nO\r\nc"}}) {
        Repo r; r.conflict("a\r\nb\r\nc", "a\r\nM\r\nc", "a\r\nO\r\nc");
        auto f = r.file("x");
        CHECK_EQ(f.conflict.blocks.size(), size_t{1});
        CHECK(!R::resolve_conflict_file(r.root(), f.conflict).ok);
        for (auto& b : f.conflict.blocks) b.choice = choice;
        CHECK_OK(R::resolve_conflict_file(r.root(), f.conflict));
        CHECK_EQ(r.get("x"), want);
        CHECK(r.g({"ls-files", "-u"}).empty());
    }
}

TEST("diff3 base and '========'-like content are parsed correctly") {
    Repo r; r.g({"config", "merge.conflictStyle", "diff3"});
    r.conflict("a\nTitle\n==========\nz\n", "a\nMine\n==========\nz\n", "a\nTheirs\n==========\nq\nz\n");
    auto f = r.file("x");
    CHECK(!f.conflict.blocks.empty());
    CHECK(!f.conflict.blocks[0].base_lines.empty());
    for (auto& b : f.conflict.blocks) b.choice = ConflictChoice::Theirs;
    CHECK_OK(R::resolve_conflict_file(r.root(), f.conflict));
    CHECK_EQ(r.get("x"), std::string("a\nTheirs\n==========\nq\nz\n"));
}

TEST("a conflicted file edited meanwhile is not overwritten; half-edited markers lose nothing") {
    Repo r; r.conflict("a\n", "b\n", "c\n");
    auto f = r.file("x");
    f.conflict.blocks[0].choice = ConflictChoice::Ours;
    r.put("x", "<<<<<<< HEAD\nhand edited\n");
    CHECK(!R::resolve_conflict_file(r.root(), f.conflict).ok);
    CHECK_EQ(r.get("x"), std::string("<<<<<<< HEAD\nhand edited\n"));
    f = r.file("x");
    CHECK(f.conflict.whole_file());
    f.conflict.whole_choice = ConflictChoice::Both;
    CHECK(!R::resolve_conflict_file(r.root(), f.conflict).ok); // Marker still there
    r.put("x", "hand edited\n");
    f = r.file("x"); f.conflict.whole_choice = ConflictChoice::Both;
    CHECK_OK(R::resolve_conflict_file(r.root(), f.conflict));
    CHECK_EQ(r.index("x"), std::string("hand edited\n"));
}

TEST("modify/delete and binary conflicts can be resolved either way") {
    for (bool ours : {true, false}) {
        Repo r; r.put("x", "1\n"); r.put("k", "1\n"); r.commit();
        r.g({"checkout", "-q", "-b", "o"}); r.g({"rm", "-q", "x"}); r.commit();
        r.g({"checkout", "-q", "main"}); r.put("x", "2\n"); r.commit(); r.g({"merge", "o"});
        auto f = r.file("x");
        CHECK(f.is_conflicted && f.conflict.whole_file() && f.conflict.ours_exists && !f.conflict.theirs_exists);
        f.conflict.whole_choice = ours ? ConflictChoice::Ours : ConflictChoice::Theirs;
        CHECK_OK(R::resolve_conflict_file(r.root(), f.conflict));
        CHECK_EQ(r.get("x"), std::string(ours ? "2\n" : "<missing>"));
        CHECK_OK(R::commit(r.root(), "merged", ""));
        CHECK(R::load(r.root()).in_progress == InProgress::None);

        Repo b;
        std::string z("\0", 1);
        b.conflict(z + "1", z + "2", z + "3");
        f = b.file("x");
        CHECK(f.conflict.whole_file());
        f.conflict.whole_choice = ours ? ConflictChoice::Ours : ConflictChoice::Theirs;
        CHECK_OK(R::resolve_conflict_file(b.root(), f.conflict));
        CHECK_EQ(b.get("x"), z + (ours ? "2" : "3"));
    }
}

TEST("choices survive a refresh only while the file is unchanged") {
    Repo r; r.conflict("a\n", "b\n", "c\n");
    auto f = r.file("x");
    f.conflict.blocks[0].choice = ConflictChoice::Theirs;
    auto again = r.file("x").conflict;
    again.adopt_choices(f.conflict);
    CHECK(again.all_resolved());
    r.put("x", "new top\n" + r.get("x"));
    again = r.file("x").conflict;
    again.adopt_choices(f.conflict);
    CHECK(!again.all_resolved());
}

// ───────────── Commit, branches ─────────────

TEST("commit: unicode, quotes, body, nothing staged, failing hook") {
    Repo r; r.put("a", "1\n"); r.commit();
    auto none = R::commit(r.root(), "x", "");
    CHECK(!none.ok);
    CHECK_EQ(none.message, std::string("Nothing staged to commit"));
    r.put("a", "2\n"); r.g({"add", "a"});
    CHECK_OK(R::commit(r.root(), "it's \"$HOME\" `x` caf\xc3\xa9", "line 1\nline 2"));
    CHECK_EQ(r.g({"log", "-1", "--format=%B"}), std::string("it's \"$HOME\" `x` caf\xc3\xa9\n\nline 1\nline 2\n\n"));
    r.put(".git/hooks/pre-commit", "#!/bin/sh\necho 'lint says no' >&2\nexit 1\n");
    fs::permissions(r.dir / ".git/hooks/pre-commit", fs::perms::owner_all);
    r.put("a", "3\n"); r.g({"add", "a"});
    auto bad = R::commit(r.root(), "x", "");
    CHECK(!bad.ok);
    CHECK_EQ(bad.message, std::string("Commit failed: lint says no"));
}

TEST("switching to a branch that shares its name with a file or tag") {
    Repo r; r.put("docs", "1\n"); r.commit();
    r.g({"branch", "docs"}); r.g({"tag", "docs"});
    auto s = R::load(r.root());
    CHECK_EQ(s.branches.size(), size_t{2});
    for (auto& b : s.branches) if (!b.is_current) CHECK_EQ(b.name, std::string("docs"));
    CHECK_OK(R::checkout_branch(r.root(), "docs"));
    CHECK_EQ(R::load(r.root()).branch, std::string("docs"));
    CHECK(!R::checkout_branch(r.root(), "missing").ok);
}

// ───────────── Rebase ─────────────

TEST("rebase: reorder, squash, fixup, drop, down to the root") {
    Repo r;
    for (int i = 0; i < 5; ++i) { r.put("f" + std::to_string(i), "x\n"); r.commit("c" + std::to_string(i)); }
    auto p = R::build_rebase_plan(r.root());
    CHECK(p.onto_root);
    std::swap(p.entries[1], p.entries[2]);           // c0 c2 c1 c3 c4
    p.entries[2].action = RebaseAction::Fixup;       // c1 into c2
    p.entries[3].action = RebaseAction::Drop;        // c3 gone
    p.entries[4].action = RebaseAction::Squash;      // c4 into c2, keeps message
    CHECK_OK(R::execute_rebase(r.root(), p));
    CHECK_EQ(r.log(), std::string("c2\nc0\n"));
    CHECK(r.g({"log", "-1", "--format=%b"}).find("c4") != std::string::npos);
    CHECK_EQ(r.get("f3"), std::string("<missing>"));
    CHECK_EQ(r.get("f4"), std::string("x\n"));
}

TEST("rebase refuses plans that would lose commits") {
    Repo r;
    for (int i = 0; i < 3; ++i) { r.put("f" + std::to_string(i), "x\n"); r.commit("c" + std::to_string(i)); }
    auto p = R::build_rebase_plan(r.root());
    r.put("late", "x\n"); r.commit("late");
    CHECK(!R::execute_rebase(r.root(), p).ok);
    CHECK_EQ(r.log(), std::string("late\nc2\nc1\nc0\n"));
    p = R::build_rebase_plan(r.root());
    for (auto& e : p.entries) e.action = RebaseAction::Drop;
    CHECK(!R::execute_rebase(r.root(), p).ok);
    p = R::build_rebase_plan(r.root());
    p.entries[0].action = RebaseAction::Squash;
    CHECK(!R::execute_rebase(r.root(), p).ok);
    r.put("late", "dirty\n");
    CHECK(!R::execute_rebase(r.root(), R::build_rebase_plan(r.root())).ok);
    CHECK_EQ(r.log(), std::string("late\nc2\nc1\nc0\n"));
}

TEST("rebase plan stops at merges and ignores autosquash and updateRefs settings") {
    Repo r; r.put("a", "1\n"); r.commit("root");
    r.g({"checkout", "-q", "-b", "o"}); r.put("b", "1\n"); r.commit("side");
    r.g({"checkout", "-q", "main"}); r.put("c", "1\n"); r.commit("m1");
    r.g({"merge", "-q", "--no-ff", "-m", "merge", "o"});
    r.put("d", "1\n"); r.commit("t1"); r.put("e", "1\n"); r.commit("fixup! t1");
    for (auto k : {"rebase.autoSquash", "rebase.updateRefs", "rebase.rebaseMerges"}) r.g({"config", k, "true"});
    auto p = R::build_rebase_plan(r.root());
    CHECK_EQ(p.entries.size(), size_t{2});
    std::swap(p.entries[0], p.entries[1]);
    CHECK_OK(R::execute_rebase(r.root(), p));
    CHECK_EQ(r.g({"log", "--first-parent", "--format=%s"}), std::string("t1\nfixup! t1\nmerge\nm1\nroot\n"));
}

TEST("a rebase that stops on a conflict can be continued or aborted") {
    for (bool cont : {true, false}) {
        Repo r; r.put("x", "0\n"); r.commit("c0"); r.put("x", "1\n"); r.commit("c1"); r.put("x", "2\n"); r.commit("c2");
        auto p = R::build_rebase_plan(r.root());
        std::swap(p.entries[1], p.entries[2]);
        CHECK(!R::execute_rebase(r.root(), p).ok);
        CHECK(R::load(r.root()).in_progress == InProgress::Rebase);
        CHECK(!R::execute_rebase(r.root(), p).ok);
        if (!cont) {
            CHECK_OK(R::abort_operation(r.root()));
            CHECK_EQ(r.log(), std::string("c2\nc1\nc0\n"));
            continue;
        }
        CHECK(!R::continue_operation(r.root()).ok);
        for (int i = 0; i < 3 && R::load(r.root()).in_progress != InProgress::None; ++i) {
            for (auto& f : R::load(r.root()).files) {
                if (!f.is_conflicted) continue;
                for (auto& b : f.conflict.blocks) b.choice = ConflictChoice::Theirs;
                CHECK_OK(R::resolve_conflict_file(r.root(), f.conflict));
            }
            R::continue_operation(r.root());
        }
        CHECK(R::load(r.root()).in_progress == InProgress::None);
        CHECK_EQ(r.log(), std::string("c1\nc2\nc0\n"));
    }
}

TEST("shallow clones are never rebased from a false root") {
    Repo r;
    for (int i = 0; i < 4; ++i) { r.put("f" + std::to_string(i), "x\n"); r.commit("c" + std::to_string(i)); }
    fs::path c = r.dir.string() + "-shallow";
    r.g({"clone", "-q", "--depth", "2", "file://" + r.root(), c.string()});
    auto p = R::build_rebase_plan(c.string());
    CHECK_EQ(p.entries.size(), size_t{1});
    CHECK(!p.onto_root);
    fs::remove_all(c);
}

// ───────────── Remotes ─────────────

TEST("push publishes a new branch, then pull and fetch work") {
    Repo r; r.put("a", "1\n"); r.commit("c0");
    CHECK(!R::run_remote(r.root(), RemoteOp::Push, {}).ok);
    CHECK(!R::run_remote(r.root(), RemoteOp::Fetch, {}).ok);
    fs::path bare = r.dir.string() + "-bare", other = r.dir.string() + "-other";
    r.g({"init", "-q", "--bare", bare.string()});
    r.g({"remote", "add", "up", bare.string()});
    int lines = 0;
    auto count = [&](const std::string&) { ++lines; };
    CHECK_OK(R::run_remote(r.root(), RemoteOp::Push, count));
    CHECK(lines > 0);
    CHECK_EQ(R::load(r.root()).branches[0].upstream, std::string("up/main"));
    r.put("a", "2\n"); r.commit("c1");
    CHECK_EQ(R::load(r.root()).ahead, 1);
    CHECK_OK(R::run_remote(r.root(), RemoteOp::Push, {}));
    CHECK_EQ(R::load(r.root()).ahead, 0);

    r.g({"clone", "-q", "-b", "main", bare.string(), other.string()});
    for (auto [k, v] : std::vector<std::pair<std::string, std::string>>{{"user.name", "T"}, {"user.email", "t@e"}})
        Repo::run(other, {"config", k, v});
    Repo::run(other, {"commit", "-q", "--allow-empty", "-m", "remote"});
    Repo::run(other, {"push", "-q"});
    CHECK_OK(R::run_remote(r.root(), RemoteOp::Fetch, {}));
    CHECK_EQ(R::load(r.root()).behind, 1);
    r.put("b", "1\n"); r.commit("local");
    auto rejected = R::run_remote(r.root(), RemoteOp::Push, {});
    CHECK(!rejected.ok);
    CHECK(rejected.message.find("rejected") != std::string::npos);
    r.g({"config", "pull.rebase", "false"});
    CHECK_OK(R::run_remote(r.root(), RemoteOp::Pull, {}));
    CHECK_OK(R::run_remote(r.root(), RemoteOp::Push, {}));
    r.g({"checkout", "-q", "--detach"});
    CHECK(!R::run_remote(r.root(), RemoteOp::Push, {}).ok);
    fs::remove_all(bare); fs::remove_all(other);
}

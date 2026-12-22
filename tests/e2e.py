#!/usr/bin/env python3
"""Drives the real app in a pseudo-terminal and checks both the screen and the repository.

usage: e2e.py path/to/gitforge [test name filter]
"""
import concurrent.futures, fcntl, os, pty, re, select, shutil, signal, struct, subprocess, sys
import tempfile, termios, time, traceback, unicodedata

APP = os.path.abspath(sys.argv[1])
TESTS = []
ESC, ENTER, DOWN = "\x1b[27u", "\r", "\x1b[B"


def test(fn):
    TESTS.append(fn)
    return fn


def sh(cwd, *args, check=True):
    r = subprocess.run(["git", "-C", cwd, *args], capture_output=True, text=True)
    if check and r.returncode:
        raise AssertionError(f"git {args}: {r.stderr}")
    return r.stdout


class Repo:
    def __init__(self):
        self.dir = os.path.realpath(tempfile.mkdtemp(prefix="gitforge-e2e-"))
        sh(self.dir, "init", "-q")
        sh(self.dir, "symbolic-ref", "HEAD", "refs/heads/main")
        for k, v in (("user.name", "T"), ("user.email", "t@example.com"), ("commit.gpgsign", "false")):
            sh(self.dir, "config", k, v)

    def git(self, *a, **k):
        return sh(self.dir, *a, **k)

    def put(self, path, text):
        full = os.path.join(self.dir, path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", newline="") as f:
            f.write(text)

    def get(self, path):
        with open(os.path.join(self.dir, path), newline="") as f:
            return f.read()

    def commit(self, msg):
        self.git("add", "-A")
        self.git("commit", "-qm", msg)


class App:
    """The running app and a small terminal emulator holding its screen."""

    def __init__(self, *args, cols=110, rows=32, cwd=None):
        self.cols, self.rows = cols, rows
        self.cells = [[" "] * cols for _ in range(rows)]
        self.x = self.y = 0
        self.buf = b""
        self.raw = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
            if cwd:
                os.chdir(cwd)
            os.environ["TERM"] = "xterm-256color"
            os.execv(APP, [APP, *args])
        self.status = None

    def pump(self, t=0.05):
        while select.select([self.fd], [], [], t)[0]:
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return False
            if not data:
                return False
            self.raw += data
            self.buf += data
            self.draw()
            t = 0
        return True

    def draw(self):
        text = self.buf.decode("utf-8", "ignore")
        # Keep an incomplete sequence or character for the next read
        cut = re.search(r"\x1b(\[[0-9;:?<>]*)?$", text)
        tail = cut.group(0).encode() if cut else b""
        if cut:
            text = text[: cut.start()]
        for n in (3, 2, 1):
            if not tail and len(self.buf) >= n and self.buf[-n] >= 0xC0:
                need = 4 if self.buf[-n] >= 0xF0 else 3 if self.buf[-n] >= 0xE0 else 2
                if n < need:
                    tail = self.buf[-n:]
        self.buf = tail
        for m in re.finditer(r"\x1b\[([0-9;:?<>]*)([A-Za-z])|(.)", text, re.S):
            if m.group(3):
                c = m.group(3)
                if unicodedata.combining(c):
                    continue
                w = 2 if unicodedata.east_asian_width(c) in "WF" else 1
                if self.y < self.rows and self.x + w <= self.cols:
                    self.cells[self.y][self.x] = c
                    if w == 2:
                        self.cells[self.y][self.x + 1] = ""
                self.x += w
            elif m.group(2) == "H":
                r, c = (m.group(1).split(";") + ["1"])[:2]
                self.y, self.x = int(r) - 1, int(c) - 1

    def screen(self):
        return "\n".join("".join(r).rstrip() for r in self.cells)

    def wait(self, what, timeout=25, gone=False):
        end = time.time() + timeout
        while time.time() < end:
            alive = self.pump()
            ok = what() if callable(what) else what in self.screen()
            if bool(ok) != gone:
                return
            if not alive:
                break
        raise AssertionError(f"{'still' if gone else 'never'} {what!r}:\n{self.screen()}")

    def keys(self, *ks):
        for k in ks:
            os.write(self.fd, k.encode())
            self.pump(0.06)

    def find(self, text):
        for y, r in enumerate(self.cells):
            x = "".join(c or "\0" for c in r).find(text)
            if x >= 0:
                return x, y
        raise AssertionError(f"not on screen: {text}\n{self.screen()}")

    def click(self, text, dx=1):
        x, y = self.find(text)
        self.keys(f"\x1b[<0;{x + dx + 1};{y + 1}M", f"\x1b[<0;{x + dx + 1};{y + 1}m")

    def resize(self, cols, rows):
        self.pump()
        self.cols, self.rows = cols, rows
        self.cells = [[" "] * cols for _ in range(rows)]
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        os.kill(self.pid, signal.SIGWINCH)

    def exited(self, timeout=15):
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.02)
            pid, st = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.status = st
                return os.waitstatus_to_exitcode(st)
        raise AssertionError("app did not exit\n" + self.screen())

    def quit(self):
        self.keys("q")
        assert self.exited() == 0
        assert b"\x1b[?1049l" in self.raw and b"\x1b[?2004l" in self.raw, "terminal not restored"

    def kill(self):
        if self.status is None:
            try:
                os.kill(self.pid, signal.SIGKILL)
                os.waitpid(self.pid, 0)
            except OSError:
                pass
        os.close(self.fd)


def started(repo, **k):
    a = App(repo.dir, **k)
    a.wait("GitForge")
    a.wait("LIVE")
    return a


@test
def stage_commit_unicode_and_long_subject(ctx):
    r = ctx.repo()
    r.put("a.txt", "1\n"); r.commit("base"); r.put("a.txt", "2\n")
    a = ctx.app(r)
    a.keys("s"); a.wait("Staged a.txt")
    a.keys("c"); a.wait("1 file staged")
    subject = "café 漢字 " + "x" * 70 + " END"
    a.keys(subject); a.wait("END")
    a.keys("\x7f", "D", "\t"); a.keys("why: “quotes”", ENTER); a.wait("Working tree clean")
    assert r.git("log", "-1", "--format=%B").strip() == subject + "\n\nwhy: “quotes”"
    a.quit()


@test
def failed_commit_keeps_the_message(ctx):
    r = ctx.repo()
    r.put("a", "1\n"); r.commit("base"); r.put("a", "2\n"); r.git("add", "a")
    hook = os.path.join(r.dir, ".git/hooks/pre-commit")
    r.put(".git/hooks/pre-commit", "#!/bin/sh\necho lint failed\nexit 1\n"); os.chmod(hook, 0o755)
    a = ctx.app(r)
    a.keys("c"); a.keys("my long message", ENTER)
    a.wait("lint failed"); a.wait("my long message")
    os.remove(hook)
    a.keys(ENTER); a.wait("Working tree clean")
    assert r.git("log", "-1", "--format=%s").strip() == "my long message"
    a.quit()


@test
def paste_goes_only_into_text_fields(ctx):
    r = ctx.repo()
    r.put("a", "1\n"); r.commit("base"); r.put("a", "2\n")
    a = ctx.app(r)
    a.keys("\x1b[200~xsxq\x1b[201~"); time.sleep(0.5); a.pump()
    assert r.get("a") == "2\n" and "LIVE" in a.screen()
    a.keys("s"); a.wait("Staged a")
    a.keys("c"); a.keys("\x1b[200~Title\n\nbody 1\nbody 2\x1b[201~"); a.wait("body 1 body 2")
    a.keys(ENTER); a.wait("Working tree clean")
    assert r.git("log", "-1", "--format=%B").strip() == "Title\n\nbody 1\nbody 2"
    a.quit()


@test
def lines_staged_one_after_another_when_typing_fast(ctx):
    r = ctx.repo()
    r.put("f", "a\nb\nc\n"); r.commit("base"); r.put("f", "a\nNEW1\nb\nNEW2\nc\nNEW3\n")
    a = ctx.app(r)
    a.keys("l"); a.wait("LINE MODE")
    os.write(a.fd, b"ss"); a.wait(lambda: r.git("show", ":f") == "a\nNEW1\nb\nNEW2\nc\n")
    a.wait("+ Stage Line")
    a.keys("s"); a.wait(lambda: r.git("show", ":f") == r.get("f"))
    a.wait("Unstage Line"); a.keys("s")
    a.wait(lambda: r.git("show", ":f").count("NEW") == 2)
    a.keys(ESC); a.wait("LINE MODE", gone=True)
    a.quit()


@test
def mouse_hunk_and_untracked_line(ctx):
    r = ctx.repo()
    r.put("f", "a\n"); r.commit("base"); r.put("f", "b\n"); r.put("new.txt", "one\ntwo\n")
    a = ctx.app(r)
    a.click("+ Stage Hunk"); a.wait("Staged hunk #1")
    assert r.git("show", ":f") == "b\n"
    a.wait("Unstage Hunk"); a.click("new.txt"); a.wait("two")
    a.click("two"); a.wait("+ Stage Line"); a.click("+ Stage Line")
    a.wait(lambda: r.git("show", ":new.txt", check=False) == "two\n")
    a.quit()


@test
def discard_untracked_and_undo_twice(ctx):
    r = ctx.repo()
    r.put("a", "1\n"); r.put("b", "1\n"); r.commit("base")
    r.put("a", "A\n"); r.put("b", "B\n"); r.put("c", "precious\n")
    a = ctx.app(r)
    os.write(a.fd, b"xxx"); a.wait("Working tree clean")
    assert (r.get("a"), r.get("b"), os.path.exists(r.dir + "/c")) == ("1\n", "1\n", False)
    os.write(a.fd, b"uuu"); a.wait("Changes (3)")
    assert (r.get("a"), r.get("b"), r.get("c")) == ("A\n", "B\n", "precious\n")
    a.keys("u"); a.wait("Nothing to undo")
    a.quit()


@test
def conflict_by_keyboard(ctx):
    r = ctx.repo()
    base = "".join(f"l{i}\n" for i in range(60))
    r.put("x", base); r.commit("base")
    r.git("checkout", "-qb", "o"); r.put("x", base.replace("l2\n", "T2\n").replace("l55\n", "T55\n")); r.commit("t")
    r.git("checkout", "-q", "main"); r.put("x", base.replace("l2\n", "O2\n").replace("l55\n", "O55\n")); r.commit("o")
    r.git("merge", "o", check=False)
    a = ctx.app(r)
    a.wait("2 unresolved"); a.keys("2")
    a.wait("O55")  # The view follows to the next conflict
    a.keys("r"); a.wait("refreshed"); a.wait("1 unresolved")  # Choices survive a refresh
    a.keys("3"); a.wait("Save & Mark Resolved"); a.keys(ENTER); a.wait("Resolved & staged")
    assert r.get("x") == base.replace("l2\n", "T2\n").replace("l55\n", "O55\nT55\n")
    a.wait("MERGING", gone=True) if "MERGING" in a.screen() else None
    a.keys("C"); a.wait("Finished merge")
    assert len(r.git("log", "-1", "--format=%P").split()) == 2
    a.quit()


@test
def modify_delete_conflict_and_abort(ctx):
    r = ctx.repo()
    r.put("x", "1\n"); r.commit("base")
    r.git("checkout", "-qb", "o"); r.git("rm", "-q", "x"); r.git("commit", "-qm", "rm")
    r.git("checkout", "-q", "main"); r.put("x", "2\n"); r.commit("edit"); r.git("merge", "o", check=False)
    a = ctx.app(r)
    a.wait("They deleted this file"); a.keys("2"); a.wait("Enter to apply"); a.keys(ENTER)
    a.wait("Resolved: deleted x")
    a.keys("A"); a.wait("Press A again"); assert os.path.exists(r.dir + "/.git/MERGE_HEAD")
    a.keys("A"); a.wait("Aborted merge")
    assert r.get("x") == "2\n" and not os.path.exists(r.dir + "/.git/MERGE_HEAD")
    a.quit()


@test
def rebase_reorder_fixup_then_conflict_and_abort(ctx):
    r = ctx.repo()
    for i in range(4):
        r.put(f"f{i}", "x\n"); r.commit(f"c{i}")
    a = ctx.app(r)
    a.keys("i"); a.wait("VISUAL INTERACTIVE REBASE")
    a.keys("j", "j", "K"); a.keys("j", "f", ENTER); a.wait("Interactive rebase completed")
    assert r.git("log", "--format=%s").split() == ["c3", "c2", "c0"]
    for i in range(2):
        r.put("x", f"{i}\n"); r.commit(f"x{i}")
    a.keys("r"); a.wait("refreshed")
    a.keys("i"); a.wait("x1"); a.keys(*"jjjjK", ENTER); a.wait("Rebase stopped")
    a.wait("REBASE"); a.keys("i"); a.wait("is in progress")
    a.keys("A"); a.wait("Press A again"); a.keys("A"); a.wait("Aborted rebase")
    assert r.git("log", "-1", "--format=%s").strip() == "x1"
    a.quit()


@test
def history_scrolls_and_shows_patches(ctx):
    r = ctx.repo()
    r.git("commit", "-q", "--allow-empty", "-m", "first of all")
    for i in range(45):
        r.git("commit", "-q", "--allow-empty", "-m", f"commit {i}")
    r.put("d/ü.py", "x = 'é'\n"); r.put("b.txt", "t\n"); r.commit("files")
    a = ctx.app(r)
    a.keys("2"); a.wait("d/ü.py  +1 -0"); a.wait("b.txt  +1 -0"); a.wait("x = 'é'")
    assert "first of all" not in a.screen()
    for _ in range(3):
        os.write(a.fd, b"j" * 20); a.pump(0.3)
    a.wait("first of all"); a.wait("No file changes in this commit")
    a.keys(*"kj" * 4); a.wait("No file changes in this commit")
    a.quit()


@test
def branches_list_scrolls_and_mouse_does_not_pin_it(ctx):
    r = ctx.repo()
    r.put("a", "1\n"); r.commit("base")
    for i in range(40):
        r.git("branch", f"b{i:02}")
    a = ctx.app(r)
    a.keys("b"); a.wait("Switch branch"); a.keys("\x1b[<35;50;12M")
    a.keys(*[DOWN] * 6); a.keys("\x1b[A" * 7)
    a.keys(ESC); a.wait("Switch branch", gone=True)
    a.keys("b"); a.keys("b37"); a.wait("b37"); a.keys(ENTER); a.wait("Switched to b37")
    assert r.git("branch", "--show-current").strip() == "b37"
    # The app keeps these keys until the new branch is loaded, however long git takes
    a.keys("b"); a.keys("\x1b[A"); a.wait("Switch branch")
    a.wait(lambda: len(set(re.findall(r"b\d\d", a.screen()))) > 10)
    a.keys(ESC); a.quit()


@test
def closing_a_dialog_never_shows_another(ctx):
    r = ctx.repo(); r.put("a", "1\n"); r.commit("base")
    a = ctx.app(r)
    for _ in range(4):
        a.keys("c"); a.wait("COMMIT CHANGES"); a.keys("\x1b[27u")
        for _ in range(12):
            a.pump(0.01); assert "Type a command" not in a.screen()
        a.wait("COMMIT CHANGES", gone=True)
    a.keys("c"); a.wait("COMMIT CHANGES"); a.keys("\x1b"); a.wait("COMMIT CHANGES", gone=True)  # Plain Escape byte
    a.keys("\x10"); a.wait("Type a command"); a.keys("theme", ENTER); a.wait("Theme: Catppuccin")
    a.quit()


@test
def push_publish_pull_and_quit_during_transfer(ctx):
    r = ctx.repo(); r.put("a", "1\n"); r.commit("base")
    bare = ctx.path("bare"); subprocess.run(["git", "init", "-q", "--bare", bare], check=True)
    r.git("remote", "add", "origin", bare)
    a = ctx.app(r)
    a.keys("P"); a.wait("Published to origin/main")
    assert r.git("rev-parse", "main") == sh(bare, "rev-parse", "main")
    a.keys("f"); a.wait("Fetch complete"); a.keys("p"); a.wait("Pull complete")
    hook = os.path.join(r.dir, ".git/hooks/pre-push")
    r.put(".git/hooks/pre-push", "#!/bin/sh\nsleep 60\n"); os.chmod(hook, 0o755)
    r.put("a", "2\n"); r.commit("more")
    a.keys("r"); a.wait("refreshed"); a.keys("P"); a.wait("Pushing")
    r.put("z", "1\n"); a.keys("r"); a.wait("Changes (1)"); a.keys("s"); a.wait("Staged z")  # Not blocked
    a.keys("q"); a.wait("again to stop it"); a.keys("q")
    assert a.exited() == 0


@test
def starts_in_a_subfolder_odd_sizes_and_signals(ctx):
    r = ctx.repo(); r.put("sub/a", "1\n"); r.commit("base"); r.put("sub/a", "漢字\n")
    a = App(cwd=r.dir + "/sub"); ctx.apps.append(a); a.wait("LIVE"); a.wait("漢字")
    for size in ((40, 14), (45, 16), (10, 3), (60, 20), (200, 50)):
        a.resize(*size)
        if size[0] < 40:
            a.wait("Terminal"); continue
        a.wait("GitForge")
        for k in ("c", "b", "i", "\x10"):
            a.keys(k); time.sleep(0.2); a.keys("\x1b[27u"); time.sleep(0.15)
    a.wait("漢字")
    os.kill(a.pid, signal.SIGTERM)
    assert a.exited() == 0 and b"\x1b[?1049l" in a.raw


@test
def demo_help_and_bad_paths(ctx):
    plain = ctx.path("plain"); os.makedirs(plain)
    a = App("--demo", cwd=plain); ctx.apps.append(a); a.wait("DEMO MODE")
    for k in ("s", "j", "1", ENTER, "c", "msg", ENTER, "2", "i", ENTER, "x", "u", "P", "r", "\t", "l", "s", ESC):
        a.keys(k)
    a.pump(0.3); a.quit()
    a = App(cwd=plain); ctx.apps.append(a); a.wait("DEMO MODE"); a.quit()
    for args, code in ((["--help"], 0), ([plain], 1), (["/no/such/dir"], 1), (["--nope"], 2)):
        p = subprocess.run([APP, *args], capture_output=True, text=True, stdin=subprocess.DEVNULL)
        assert p.returncode == code, (args, p)


@test
def idle_app_uses_no_cpu(ctx):
    r = ctx.repo(); r.put("a", "1\n"); r.commit("base")
    a = ctx.app(r); a.pump(1.0)
    ps = lambda: subprocess.run(["ps", "-o", "time=", "-p", str(a.pid)], capture_output=True, text=True).stdout.strip()
    before, size = ps(), len(a.raw); time.sleep(2); a.pump()
    assert ps() == before and len(a.raw) == size
    a.quit()


class Ctx:
    def __init__(self):
        self.apps, self.dirs = [], []

    def repo(self):
        r = Repo(); self.dirs.append(r.dir); return r

    def path(self, name):
        d = tempfile.mkdtemp(prefix="gitforge-e2e-"); self.dirs.append(d); return os.path.join(d, name)

    def app(self, repo, **k):
        a = started(repo, **k); self.apps.append(a); return a


def run(fn):
    ctx, t = Ctx(), time.time()
    try:
        fn(ctx)
        return fn.__name__, None, time.time() - t
    except Exception:
        return fn.__name__, traceback.format_exc(), time.time() - t
    finally:
        for a in ctx.apps:
            a.kill()
        for d in ctx.dirs:
            shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    wanted = [t for t in TESTS if len(sys.argv) < 3 or sys.argv[2] in t.__name__]
    failed = 0
    with concurrent.futures.ProcessPoolExecutor(min(6, len(wanted))) as pool:
        for name, err, took in pool.map(run, wanted):
            print(f"{'FAIL' if err else 'ok  '} {name} ({took:.1f}s)" + (f"\n{err}" if err else ""), flush=True)
            failed += bool(err)
    print(f"{len(wanted) - failed} of {len(wanted)} end-to-end tests passed")
    sys.exit(bool(failed) or not wanted)

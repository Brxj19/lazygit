# GitForge — App-Grade C++20 Git TUI

A zero-flicker, mouse + keyboard C++20 terminal Git client engineered to feel like a native desktop software app rather than a retro CLI tool.

## Features Implemented

### Milestone 1 — Zero-Flicker `term/` Rendering Core
- **Double-Buffered Cell Engine (`src/term/canvas.hpp`, `src/term/renderer.hpp`)**:
  - Per-cell 24-bit `Rgba` Porter-Duff alpha compositing (dimmed modal backdrops & hover tints).
  - `DEC 2026` Synchronized Output + cell diffing (single `write()` syscall per frame, 0% flicker).
- **Modern Terminal Input (`src/term/terminal.hpp`)**:
  - RAII raw mode + alternate screen + `SIGWINCH` & worker wakeup self-pipes.
  - SGR `1003`/`1006` any-event mouse tracking (hover states, click targets, scroll wheel, drag-to-resize sidebar).
  - Kitty keyboard protocol (`\x1b[>1u`) with clean legacy terminal fallback.
  - Demand-driven `poll()` loop: **0% CPU when idle**, smooth **60 FPS** during animations.

### Milestone 2 — Async Git Daily Driver + Syntax & Word Diffs
- **Multi-Language Syntax Highlighting & Word-Level Diff (`src/diff/highlighter.hpp`)**:
  - Native syntax highlighting (C/C++, Rust, Go, Python, JS/TS, JSON, Shell, CMake) *inside* interactive staging.
  - Intra-line word-level diff highlights on modified line pairs (`delta`/GitHub style).
- **Non-Blocking Async Git Worker & Batched Loader (`src/git/worker.hpp`, `src/git/repo_loader.hpp`)**:
  - Constant-time batched Git loading (`status --porcelain=v2 --branch` + single `diff --cached` + single `diff`).
  - Real **hunk-level staging/unstaging**, floating **Commit Modal (`c`)**, **Branch Switcher (`b`)**, async **History Patch Viewer (`2`)**, and **Safe Discard (`x`) + Snapshot Undo (`u`)**.
- **Live macOS File Watcher (`src/git/watcher.cpp`)**:
  - FSEvents-based auto-refresh whenever files at any depth or `.git` refs change externally. On Linux, press `r` to refresh.

### Milestone 3 — Power Git Workflows
- **Single-Line Interactive Staging & Unstaging (`Enter` / click diff line)**:
  - Computes the exact new index content for individual `+` / `-` lines right inside the syntax-highlighted diff view, including CRLF files, missing final newlines and untracked files.
- **3-Way Merge Conflict Resolver (`src/git/conflict.hpp`)**:
  - Auto-detects `porcelain=v2` unmerged files, parses `OURS` / `BASE` (`diff3`) / `THEIRS` blocks into elevated cards with one-click & hotkey **`1` (Ours)**, **`2` (Theirs)**, **`3` (Both)**, and **`Enter` (Save & Mark Resolved)**.
  - Files without markers (one side deleted the file, or it is binary) offer the same keys for the whole file.
  - **`C`** continues and **`A`** aborts a merge, rebase, cherry-pick or revert that stopped on conflicts.
- **Visual Interactive Rebase Studio (`i`, `src/git/rebase.hpp`)**:
  - Reorder commits (`K`/`J` or `↑`/`↓` pills), assign `pick` / `squash` / `fixup` / `drop`, inspect a **Live Resulting Commit Stack Preview**, and execute natively via `GIT_SEQUENCE_EDITOR`.
- **Push (`P`) / Pull (`p`) / Fetch (`f`) with Live Progress Streaming**:
  - Streams live remote transfer progress into an animated bottom-right progress card without freezing the UI.

## Build & Run
```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build

# Open the current repository, any other one, or a sample with a merge conflict to try things on:
./build/gitforge
./build/gitforge /path/to/any/git/repo
./build/gitforge --demo
```

## Tests
```bash
ctest --test-dir build --output-on-failure -j 6
```
The unit tests run every Git operation against throwaway repositories. `tests/e2e.py` drives the real app in a pseudo-terminal (needs Python 3).

## Controls
- **`Ctrl+P` / `/`** — Floating Command Palette
- **`Enter` / `l`** or click any `+`/`-` diff line — Enter **Line Staging Mode** (`s`/`Space` stages 1 line, `Esc` returns to files)
- **`s` / `Space`** or click **`[ + Stage Hunk ]`** — Stage / unstage file or hunk
- **`c`** or click **`Commit`** — Commit Modal
- **`i`** — Visual Interactive Rebase Studio (`p`/`s`/`f`/`d`, `K`/`J` reorder, `Enter` execute)
- **`1` / `2` / `3` / `Enter`** (on a conflicted file) — Accept Ours / Theirs / Both / Save & Mark Resolved
- **`n` / `N`** (on a conflicted file) — Next / previous conflict
- **`C` / `A`** — Continue / abort a merge or rebase in progress (`A` asks for a second press)
- **`P` / `p` / `f`** — Push / Pull / Fetch with live progress streaming (the first push of a branch publishes it)
- **`b`** or click **`⎇ branch`** — Branch Switcher Modal
- **`x` / `u`** — Safe Discard / Snapshot Undo
- **`Tab` or `1` / `2`** — Switch Changes / Commit History
- **`Ctrl+B`** or drag divider — Toggle / resize sidebar
- **`t`** — Switch theme (*Tokyo Night* / *Catppuccin Mocha*)
- **`q` / `Ctrl+C`** — Quit

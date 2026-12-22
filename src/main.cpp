#include "git/repo_loader.hpp"
#include "term/terminal.hpp"
#include "ui/app.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

constexpr const char* kUsage =
    "Usage: gitforge [path]    Open the Git repository at path (default: current directory)\n"
    "       gitforge --demo    Open a sample repository; nothing on disk is touched\n";

int run(int argc, char** argv) {
    std::string target = ".";
    bool demo = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") { std::cout << kUsage; return 0; }
        if (arg == "--demo") { demo = true; continue; }
        if (arg.size() > 1 && arg[0] == '-') {
            std::cerr << "gitforge: unknown option " << arg << "\n" << kUsage;
            return 2;
        }
        target = arg;
    }

    git::RepoSnapshot snap = demo ? git::RepoLoader::make_demo_repo() : git::RepoLoader::load(target);
    if (!snap.error.empty()) {
        // Without a path, a directory outside any repository opens the sample
        bool outside = snap.error.find("not a git repository") != std::string::npos;
        if (argc > 1 || !outside) {
            std::cerr << "gitforge: " << snap.error << "\n";
            return 1;
        }
        snap = git::RepoLoader::make_demo_repo();
    }
    if (snap.is_live_git) {
        // The starting folder may disappear when switching branches; the root does not
        std::error_code ec;
        std::filesystem::current_path(snap.repo_path, ec);
    }

    term::Terminal terminal;
    if (!terminal.is_tty()) {
        std::cerr << "GitForge requires an interactive terminal (TTY).\n";
        return 1;
    }
    ui::App app(terminal, std::move(snap));
    app.run();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "gitforge: " << e.what() << "\n";
        return 1;
    }
}

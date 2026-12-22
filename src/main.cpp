#include "term/terminal.hpp"
#include "ui/app.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::string target_dir = std::filesystem::current_path().string();
    if (argc >= 2) {
        target_dir = argv[1];
    }

    term::Terminal terminal;
    if (!terminal.is_tty()) {
        std::cerr << "GitForge requires an interactive terminal (TTY).\n";
        return 1;
    }

    ui::App app(terminal, target_dir);
    app.run();
    return 0;
}

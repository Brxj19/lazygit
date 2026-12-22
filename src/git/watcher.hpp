#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace git {

// Watches the working tree and the git directory, and calls back shortly after anything in
// them changes. Implemented with FSEvents on macOS, which reports edits at any depth.
// On other systems it does nothing: press r to refresh there.
class RepoWatcher {
public:
    RepoWatcher();
    ~RepoWatcher();
    RepoWatcher(const RepoWatcher&) = delete;
    RepoWatcher& operator=(const RepoWatcher&) = delete;

    // on_change runs on a background thread, never after stop() has returned
    void start(const std::vector<std::string>& paths, std::function<void()> on_change);
    void stop();

    static bool supported();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace git

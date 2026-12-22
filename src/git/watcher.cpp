#include "git/watcher.hpp"

#include <string_view>
#include <utility>

#if defined(__APPLE__)

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

namespace git {

struct RepoWatcher::Impl {
    std::function<void()> on_change;
    dispatch_queue_t queue = nullptr;
    FSEventStreamRef stream = nullptr;

    // Object writes and lock files come with every git command and never change what we show
    static bool interesting(std::string_view p) {
        auto ends = [&](std::string_view e) { return p.size() >= e.size() && p.substr(p.size() - e.size()) == e; };
        return p.find("/.git/objects/") == std::string_view::npos && !ends(".lock");
    }

    static void callback(ConstFSEventStreamRef, void* info, size_t n, void* paths,
                         const FSEventStreamEventFlags* flags, const FSEventStreamEventId*) {
        auto* self = static_cast<Impl*>(info);
        auto** list = static_cast<char**>(paths);
        for (size_t i = 0; i < n; ++i) {
            if ((flags[i] & kFSEventStreamEventFlagMustScanSubDirs) || interesting(list[i])) {
                self->on_change();
                return;
            }
        }
    }
};

RepoWatcher::RepoWatcher() = default;
RepoWatcher::~RepoWatcher() { stop(); }
bool RepoWatcher::supported() { return true; }

void RepoWatcher::start(const std::vector<std::string>& paths, std::function<void()> on_change) {
    stop();
    CFMutableArrayRef list = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    for (const auto& p : paths) {
        if (p.empty()) continue;
        if (CFStringRef s = CFStringCreateWithCString(nullptr, p.c_str(), kCFStringEncodingUTF8)) {
            CFArrayAppendValue(list, s);
            CFRelease(s);
        }
    }
    if (CFArrayGetCount(list) == 0) { CFRelease(list); return; }

    impl_ = std::make_unique<Impl>();
    impl_->on_change = std::move(on_change);
    impl_->queue = dispatch_queue_create("gitforge.watcher", DISPATCH_QUEUE_SERIAL);
    FSEventStreamContext ctx{0, impl_.get(), nullptr, nullptr, nullptr};
    // The latency groups bursts of events, such as a branch switch, into one callback
    impl_->stream = FSEventStreamCreate(nullptr, &Impl::callback, &ctx, list, kFSEventStreamEventIdSinceNow,
                                        0.15, kFSEventStreamCreateFlagFileEvents);
    CFRelease(list);
    if (!impl_->stream) { stop(); return; }
    FSEventStreamSetDispatchQueue(impl_->stream, impl_->queue);
    FSEventStreamStart(impl_->stream);
}

void RepoWatcher::stop() {
    if (!impl_) return;
    if (impl_->stream) {
        FSEventStreamStop(impl_->stream);
        FSEventStreamInvalidate(impl_->stream);
        FSEventStreamRelease(impl_->stream);
    }
    // Wait for a callback that is still running
    dispatch_sync_f(impl_->queue, nullptr, [](void*) {});
    dispatch_release(impl_->queue);
    impl_.reset();
}

} // namespace git

#else

namespace git {

struct RepoWatcher::Impl {};
RepoWatcher::RepoWatcher() = default;
RepoWatcher::~RepoWatcher() = default;
bool RepoWatcher::supported() { return false; }
void RepoWatcher::start(const std::vector<std::string>&, std::function<void()>) {}
void RepoWatcher::stop() {}

} // namespace git

#endif

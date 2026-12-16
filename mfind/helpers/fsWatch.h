#pragma once
// Filesystem change notification for --watch and --browse (docs/changes/SC-31.md).
//
// The watcher only answers "did anything relevant change since the last round?".
// A round still re-inventories the tree, but the stat pre-check in SearchSession
// means only changed files are read. When nothing changed, the round is skipped.
// Lost or overflowed events, watcher failures and a periodic reconciliation all
// fall back to a full round, so correctness never depends on event delivery.
#include <atomic>
#include <stdexcept>
#include <chrono>
#include <filesystem>
#include <csignal>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#endif

namespace fswatch {

// What a watch round depends on: the searched tree, a few files outside it
// (keywords, config) and paths Scout itself writes (the cache), which are ignored
// so a round's own output never triggers the next round.
struct Target {
    std::string root;
    std::vector<std::string> files;
    std::vector<std::string> ignored;
    bool operator==(const Target& o) const { return root == o.root && files == o.files && ignored == o.ignored; }
    bool operator!=(const Target& o) const { return !(*this == o); }
};

inline std::filesystem::path normalPath(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    return (error ? std::filesystem::path(path) : absolute).lexically_normal();
}

class Watcher {
public:
    Watcher() = default;
    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;
    ~Watcher() { stop(); }

    // Returns false when no event backend is available; callers then poll.
    bool start(const Target& target) {
        stop();
        root = normalPath(target.root).string();
        while (root.size() > 1 && root.back() == '/') root.pop_back();
        files.clear(); ignored.clear();
        for (const auto& file : target.files) if (!file.empty()) files.push_back(normalPath(file).string());
        for (const auto& file : target.ignored) if (!file.empty()) ignored.push_back(normalPath(file).string());
#if defined(__linux__)
        fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) return false;
        if (!addTree(root)) { stop(); return false; }
        for (const auto& file : files) {
            const auto path = std::filesystem::path(file);
            if (!path.parent_path().empty()) addDirectory(path.parent_path(), false);  // best effort: periodic rounds still cover it
        }
        active = true; changed = false;  // the round that follows a start covers everything before it
        return true;
#elif defined(__APPLE__)
        std::vector<std::string> paths{root};
        for (const auto& file : files) paths.push_back(std::filesystem::path(file).parent_path().string());
        CFMutableArrayRef array = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const auto& path : paths) {
            CFStringRef value = CFStringCreateWithCString(nullptr, path.c_str(), kCFStringEncodingUTF8);
            if (value) { CFArrayAppendValue(array, value); CFRelease(value); }
        }
        FSEventStreamContext context{0, this, nullptr, nullptr, nullptr};
        stream = FSEventStreamCreate(nullptr, &Watcher::callback, &context, array, kFSEventStreamEventIdSinceNow, 0.03,
                                     kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot);
        CFRelease(array);
        if (!stream) return false;
        queue = dispatch_queue_create("scout.fsevents", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(stream, queue);
        changed = false;
        if (!FSEventStreamStart(stream)) { stop(); return false; }
        active = true;
        return true;
#else
        return false;
#endif
    }

    // True if anything relevant changed since the previous call (or events may have been lost).
    bool consumeChanges() {
        if (!active) return true;
#if defined(__linux__)
        drain();
#endif
        return changed.exchange(false);
    }

    bool isActive() const { return active; }

    // Blocks up to `ms` for a relevant change without consuming it. True if one is pending.
    bool waitForChange(int ms) {
        if (!active || changed) return true;
#if defined(__linux__)
        struct pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, ms) > 0) drain();
#else
        for (int waited = 0; waited < ms && !changed; waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
        return !active || changed;
    }

    void stop() {
#if defined(__linux__)
        if (fd >= 0) { ::close(fd); fd = -1; }
        directories.clear();
#elif defined(__APPLE__)
        if (stream) { FSEventStreamStop(stream); FSEventStreamInvalidate(stream); FSEventStreamRelease(stream); stream = nullptr; }
        if (queue) { dispatch_release(queue); queue = nullptr; }
#endif
        active = false;
        changed = true;
    }

    // Whether a change at `path` (absolute, normalized) can affect a round.
    bool relevant(const std::string& path) const {
        for (const auto& skip : ignored)  // the cache file and its temporary siblings
            if (path == skip || path.compare(0, skip.size() + 5, skip + ".tmp.") == 0) return false;
        for (const auto& file : files) if (path == file) return true;
        return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
                                (root == "/" || path[root.size()] == '/'));
    }

private:
    std::atomic<bool> changed{true};
    bool active = false;
    std::string root;
    std::vector<std::string> files, ignored;

#if defined(__linux__)
    struct Directory { std::filesystem::path path; bool tree; };
    int fd = -1;
    std::map<int, Directory> directories;
    // No IN_ATTRIB: reading a file can update its atime, so a round would trigger the next one.
    // Permission-only changes are picked up by the periodic reconciliation round.
    static constexpr uint32_t kMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO |
                                      IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;

    bool addDirectory(const std::filesystem::path& dir, bool tree) {
        const int wd = inotify_add_watch(fd, dir.c_str(), kMask);
        if (wd < 0) return !tree || (errno != ENOSPC && errno != ENOMEM);  // out of watches: give up on events
        auto& entry = directories[wd];  // inotify reuses a wd when the same directory is added twice
        entry.path = dir; entry.tree = entry.tree || tree;
        return true;
    }

    // Watches every directory below `top` except .git (its churn is never searched).
    bool addTree(const std::filesystem::path& top) {
        if (!addDirectory(top, true)) return false;
        std::error_code error;
        std::filesystem::recursive_directory_iterator it(top, std::filesystem::directory_options::skip_permission_denied, error), end;
        for (; !error && it != end; it.increment(error)) {
            if (!it->is_directory(error) || it->is_symlink(error)) continue;
            if (it->path().filename() == ".git") { it.disable_recursion_pending(); continue; }
            if (!addDirectory(it->path(), true)) return false;
        }
        return true;
    }

    void drain() {
        alignas(struct inotify_event) char buffer[16384];
        for (;;) {
            const ssize_t n = ::read(fd, buffer, sizeof buffer);
            if (n <= 0) { if (n < 0 && errno == EINTR) continue; return; }
            for (ssize_t offset = 0; offset < n;) {
                const auto* event = reinterpret_cast<const struct inotify_event*>(buffer + offset);
                offset += ssize_t(sizeof(struct inotify_event) + event->len);
                if (event->mask & IN_Q_OVERFLOW) { changed = true; continue; }  // a full round reconciles everything
                auto found = directories.find(event->wd);
                if (found == directories.end()) continue;
                const Directory dir = found->second;
                if (event->mask & IN_IGNORED) { directories.erase(found); if (dir.tree) changed = true; continue; }
                const auto path = event->len ? dir.path / event->name : dir.path;
                if (relevant(path.string())) changed = true;
                if (dir.tree && (event->mask & IN_ISDIR) && (event->mask & (IN_CREATE | IN_MOVED_TO)) && event->len &&
                    path.filename() != ".git" && !addTree(path)) { stop(); return; }
            }
        }
    }
#elif defined(__APPLE__)
    FSEventStreamRef stream = nullptr;
    dispatch_queue_t queue = nullptr;
    static void callback(ConstFSEventStreamRef, void* info, size_t count, void* paths, const FSEventStreamEventFlags* flags, const FSEventStreamEventId*) {
        auto* self = static_cast<Watcher*>(info);
        auto** list = static_cast<char**>(paths);
        for (size_t i = 0; i < count; ++i) {
            const FSEventStreamEventFlags lost = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                                                 kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged;
            if ((flags[i] & lost) || self->relevant(std::filesystem::path(list[i]).lexically_normal().string())) { self->changed = true; return; }
        }
    }
#endif
};

// Decides, each poll, whether a watch round must run.
class Gate {
public:
    bool shouldScan(const std::string& backend, const Target& target) {
        const auto now = std::chrono::steady_clock::now();
        if (backend == "poll") { watcher.stop(); return true; }
        const bool targetChanged = target != watched;
        if (targetChanged) unavailable = false;
        if (unavailable) { pending = false; return true; }  // "auto" fell back to polling for this root
        if (!watcher.isActive() || targetChanged) {
            watched = target;
            if (!watcher.start(target)) {
                if (backend == "events") throw std::runtime_error("Filesystem events are not available here; use --watch-backend poll");
                unavailable = true;
                return true;
            }
            lastFull = now; pending = false;
            return true;  // the first round after (re)starting always runs
        }
        if (pending) { pending = false; watcher.consumeChanges(); return true; }
        if (watcher.consumeChanges()) return true;
        if (now - lastFull >= std::chrono::seconds(30)) { lastFull = now; return true; }  // periodic reconciliation
        return false;
    }
    // Sleeps until the next round is due: up to `ms`, but with events a relevant change wakes
    // it early, after a short debounce so an editor's save burst becomes one round.
    void pause(size_t ms, const volatile std::sig_atomic_t& running) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (running) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return;
            const int slice = int(std::min<long long>(left, 50));  // keep honouring the stop flag
            if (watcher.isActive() && !pending) {
                if (watcher.waitForChange(slice)) { std::this_thread::sleep_for(std::chrono::milliseconds(kDebounceMs)); return; }
            } else std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        }
    }
    static constexpr int kDebounceMs = 20;

    // The next call scans regardless of events (a round failed or the user asked to refresh).
    void requestScan() { pending = true; }
    bool usingEvents() const { return watcher.isActive(); }

private:
    Watcher watcher;
    Target watched;
    bool pending = false, unavailable = false;
    std::chrono::steady_clock::time_point lastFull{};
};

}  // namespace fswatch

#pragma once
// Filesystem change notification for --watch and --browse (docs/changes/SC-31.md).
//
// The watcher answers "did anything relevant change since the last round?" and, when it can,
// "which files?" (SC-42). A round for a known set of changed files rescans only those files;
// anything the watcher cannot describe file by file (directories created, moved or removed,
// ignore files, keyword or config files, lost or overflowed events, a restart) asks for a full
// round, which re-inventories the tree. A periodic reconciliation also runs a full round, so
// correctness never depends on event delivery.
#include "ignoreRules.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <ctime>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/vfs.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <map>
#include <sys/mount.h>
#include <sys/param.h>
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

// Absolute path with symlinks resolved where the path exists. FSEvents reports real paths
// (/private/tmp, not /tmp), so roots must be compared in the same form.
inline std::filesystem::path realPath(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) return std::filesystem::path(path).lexically_normal();
    auto real = std::filesystem::weakly_canonical(absolute, error);
    return (error ? absolute : real).lexically_normal();
}

// Network and FUSE filesystems accept a watch but report no changes made on other machines,
// so "auto" polls there instead of trusting a watcher that looks healthy.
inline bool remoteFilesystem(const std::string& path) {
#if defined(__linux__)
    struct statfs info{};
    if (::statfs(path.c_str(), &info) != 0) return false;
    switch (static_cast<unsigned long>(info.f_type)) {
        case 0x6969UL:       // NFS
        case 0x517BUL:       // SMB
        case 0xFF534D42UL:   // CIFS
        case 0xFE534D42UL:   // SMB2
        case 0x65735546UL:   // FUSE (sshfs, rclone, ...)
        case 0x01021997UL:   // 9p (WSL2 and VM shares)
        case 0x00C36400UL:   // Ceph
        case 0x5346414FUL:   // AFS
        case 0x47504653UL:   // GPFS
            return true;
        default:
            return false;
    }
#elif defined(__APPLE__)
    struct statfs info{};
    if (::statfs(path.c_str(), &info) != 0) return false;
    const std::string type = info.f_fstypename;
    return type == "nfs" || type == "smbfs" || type == "afpfs" || type == "webdav" || type.find("fuse") != std::string::npos;
#else
    (void)path;
    return false;
#endif
}

struct FileId { dev_t device; ino_t inode; };

class Watcher {
public:
    enum class Start { Ok, Unavailable, Remote };

    Watcher() = default;
    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;
    ~Watcher() { stop(); }

    Start start(const Target& target, bool allowRemote) {
        stop();
        root = realPath(target.root).string();
        while (root.size() > 1 && root.back() == '/') root.pop_back();
        if (!allowRemote && remoteFilesystem(root)) return Start::Remote;
        files.clear(); ignored.clear(); ignoredIds.clear();
        for (const auto& file : target.files) if (!file.empty()) files.push_back(realPath(file).string());
        for (const auto& file : target.ignored) if (!file.empty()) ignored.push_back(realPath(file).string());
        // stdout/stderr redirected to a file inside the tree must not trigger rounds either.
        for (int fd : {STDOUT_FILENO, STDERR_FILENO}) {
            struct stat st{};
            if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) ignoredIds.push_back({st.st_dev, st.st_ino});
        }
#if defined(__APPLE__)
        ruleCache.clear();
#endif
        overrides = IgnoreRules();
        overrides.loadFromFile((std::filesystem::path(root) / ".scoutignore").string());
        restart = false;
#if defined(__linux__)
        fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) return Start::Unavailable;
        if (!addTree(root, IgnoreRules())) { stop(); return Start::Unavailable; }
        for (const auto& file : files) {
            const auto path = std::filesystem::path(file);
            if (!path.parent_path().empty()) addDirectory(path.parent_path(), false, nullptr);  // best effort
        }
        active = true; changed = false;  // the round that follows a start covers everything before it
        return Start::Ok;
#elif defined(__APPLE__)
        std::vector<std::string> paths{root};
        for (const auto& file : files) paths.push_back(std::filesystem::path(file).parent_path().string());
        CFMutableArrayRef array = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const auto& path : paths) {
            CFStringRef value = CFStringCreateWithCString(nullptr, path.c_str(), kCFStringEncodingUTF8);
            if (value) { CFArrayAppendValue(array, value); CFRelease(value); }
        }
        // FSEvents can deliver events from just before the stream started; the first round
        // covers those, so anything up to the current event id is ignored.
        startId = FSEventsGetCurrentEventId();
        FSEventStreamContext context{0, this, nullptr, nullptr, nullptr};
        stream = FSEventStreamCreate(nullptr, &Watcher::callback, &context, array, kFSEventStreamEventIdSinceNow, 0.03,
                                     kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot);
        CFRelease(array);
        if (!stream) return Start::Unavailable;
        queue = dispatch_queue_create("scout.fsevents", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(stream, queue);
        changed = false;
        if (!FSEventStreamStart(stream)) { stop(); return Start::Unavailable; }
        active = true;
        return Start::Ok;
#else
        return Start::Unavailable;
#endif
    }

    // True if anything relevant changed since the previous call (or events may have been lost).
    // `paths` receives the changed files (absolute, real) when every change since the previous
    // call was a file event in the tree; it is cleared when a full round is needed.
    bool consumeChanges(std::vector<std::string>* paths = nullptr) {
        if (!active) { if (paths) paths->clear(); return true; }
#if defined(__linux__)
        drain();
#endif
        std::lock_guard<std::mutex> lock(dirtyMutex);
        const bool any = changed.exchange(false);
        if (paths) {
            paths->clear();
            if (any && !needFull) paths->assign(dirty.begin(), dirty.end());
        }
        dirty.clear(); needFull = false;
        return any;
    }
    const std::string& realRoot() const { return root; }

    // True when the watch set is stale (lost events, moved directories, ignore files changed);
    // the gate then starts the watcher again, which re-walks the tree.
    bool needsRestart() const { return restart; }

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
        if (stream) { FSEventStreamStop(stream); FSEventStreamInvalidate(stream); }
        // Wait for a callback that is already running on the queue before the filter data it
        // reads (root, files, ignored) can be replaced by the next start().
        if (queue) dispatch_sync_f(queue, nullptr, [](void*) {});
        if (stream) { FSEventStreamRelease(stream); stream = nullptr; }
        if (queue) { dispatch_release(queue); queue = nullptr; }
#endif
        active = false;
        changed = true;
        std::lock_guard<std::mutex> lock(dirtyMutex);
        dirty.clear(); needFull = true;
    }

    // Whether a change at `path` (absolute, real) can affect a round.
    bool relevant(const std::string& path) const {
        for (const auto& skip : ignored)  // the cache file and its temporary siblings
            if (path == skip || path.compare(0, skip.size() + 5, skip + ".tmp.") == 0) return false;
        for (const auto& file : files) if (path == file) return true;
        const bool inTree = path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
                                             (root == "/" || path[root.size()] == '/'));
        if (!inTree) return false;
        // Components Scout never searches.
        for (const auto& part : std::filesystem::path(path.substr(root.size())))
            if (part == ".git" || part == ".cache" || part == ".match_index") return false;
        if (!ignoredIds.empty()) {
            struct stat st{};
            if (::lstat(path.c_str(), &st) == 0)
                for (const auto& id : ignoredIds) if (id.device == st.st_dev && id.inode == st.st_ino) return false;
        }
        return true;
    }

private:
    std::atomic<bool> changed{true}, restart{false};
    // Changed files since the last consumeChanges, or needFull when they cannot be listed.
    std::mutex dirtyMutex;
    std::set<std::string> dirty;
    bool needFull = true;
    void markFull() { std::lock_guard<std::mutex> lock(dirtyMutex); needFull = true; changed = true; }
    void markFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(dirtyMutex);
        if (dirty.size() >= kMaxDirty) needFull = true; else dirty.insert(path);
        changed = true;
    }
    static constexpr size_t kMaxDirty = 4096;  // beyond this a full round is cheaper
    bool active = false;
    std::string root;
    std::vector<std::string> files, ignored;
    std::vector<FileId> ignoredIds;
    IgnoreRules overrides;

#if defined(__linux__)
    // A watched directory: inside the tree (with the ignore rules in force there), or only the
    // parent of a keyword/config file.
    struct Directory { std::filesystem::path path; bool tree; std::shared_ptr<const IgnoreRules> rules; };
    int fd = -1;
    std::map<int, Directory> directories;
    // No IN_ATTRIB: reading a file can update its atime, so a round would trigger the next one.
    // Permission-only changes are picked up by the periodic reconciliation round.
    static constexpr uint32_t kMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO |
                                      IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR;

    bool addDirectory(const std::filesystem::path& dir, bool tree, std::shared_ptr<const IgnoreRules> rules) {
        const int wd = inotify_add_watch(fd, dir.c_str(), kMask);
        if (wd < 0) return !tree || (errno != ENOSPC && errno != ENOMEM);  // out of watches: give up on events
        auto& entry = directories[wd];  // inotify reuses a wd when the same directory is added twice
        entry.path = dir;
        if (tree) { entry.tree = true; entry.rules = std::move(rules); }
        return true;
    }

    // Watches the directories a search would visit: the same .gitignore/.scoutignore rules and
    // skipped names as collectFiles, so ignored trees such as node_modules cost no watches.
    bool addTree(const std::filesystem::path& dir, IgnoreRules rules) {
        rules.loadFromFile((dir / ".gitignore").string());
        auto shared = std::make_shared<const IgnoreRules>(rules);
        if (!addDirectory(dir, true, shared)) return false;
        std::error_code error;
        for (std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, error), end;
             !error && it != end; it.increment(error)) {
            if (it->is_symlink(error) || !it->is_directory(error)) continue;
            const auto name = it->path().filename().string();
            if (name == ".git" || name == ".cache" || name == ".match_index") continue;
            if (shared->shouldIgnore(it->path()) || overrides.shouldIgnore(it->path())) continue;
            if (!addTree(it->path(), *shared)) return false;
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
                // Lost events may include a new directory that now has no watch: re-walk.
                if (event->mask & IN_Q_OVERFLOW) { restart = true; markFull(); continue; }
                auto found = directories.find(event->wd);
                if (found == directories.end()) continue;
                const Directory dir = found->second;
                if (event->mask & IN_IGNORED) { directories.erase(found); if (dir.tree) markFull(); continue; }
                if (dir.tree && (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) && dir.path == root) { restart = true; markFull(); continue; }
                if (!event->len) continue;
                const auto path = dir.path / event->name;
                const std::string name = event->name;
                if (std::find(files.begin(), files.end(), path.string()) != files.end()) { markFull(); continue; }
                if (!dir.tree) continue;
                if (name == ".gitignore" || (name == ".scoutignore" && dir.path == root)) { restart = true; markFull(); continue; }
                if (name == ".git" || name == ".cache" || name == ".match_index") continue;
                if (dir.rules && (dir.rules->shouldIgnore(path) || overrides.shouldIgnore(path))) continue;
                if (relevant(path.string())) {
                    if (event->mask & IN_ISDIR) markFull(); else markFile(path.string());
                }
                if (!(event->mask & IN_ISDIR)) continue;
                // A directory moved away keeps watches under its old paths: re-walk to drop them.
                if (event->mask & IN_MOVED_FROM) { restart = true; continue; }
                if (event->mask & (IN_CREATE | IN_MOVED_TO)) {
                    if (!addTree(path, dir.rules ? *dir.rules : IgnoreRules())) { stop(); return; }
                    markFull();  // a round that walked before the new watches were armed may have missed files
                }
            }
        }
    }
#elif defined(__APPLE__)
    FSEventStreamRef stream = nullptr;
    dispatch_queue_t queue = nullptr;
    // Ignore rules in force in each directory, built on demand. Only the serial callback queue
    // touches this; start() clears it after stop() has drained the queue.
    std::map<std::string, std::shared_ptr<const IgnoreRules>> ruleCache;

    std::shared_ptr<const IgnoreRules> rulesFor(const std::filesystem::path& dir) {
        auto found = ruleCache.find(dir.string());
        if (found != ruleCache.end()) return found->second;
        IgnoreRules rules = dir.string() == root || dir == dir.parent_path() ? IgnoreRules() : *rulesFor(dir.parent_path());
        rules.loadFromFile((dir / ".gitignore").string());
        auto shared = std::make_shared<const IgnoreRules>(std::move(rules));
        ruleCache[dir.string()] = shared;
        return shared;
    }

    // Whether a path inside the tree is excluded the way collectFiles excludes it: some component
    // is ignored by the rules of the directory that contains it.
    bool ignoredInTree(const std::filesystem::path& path) {
        std::filesystem::path current(root);
        const auto relative = path.lexically_relative(root);
        for (const auto& part : relative) {
            if (part.empty() || part == ".") continue;
            const auto next = current / part;
            if (rulesFor(current)->shouldIgnore(next) || overrides.shouldIgnore(next)) return true;
            current = next;
        }
        return false;
    }

    FSEventStreamEventId startId = 0;

    // A truncation can arrive flagged as metadata only; a fresh mtime tells it from an atime update.
    static bool modifiedJustNow(const char* path) {
        struct stat st{};
        if (::lstat(path, &st) != 0) return false;
        const auto age = std::time(nullptr) - st.st_mtimespec.tv_sec;
        return age >= 0 && age <= 2;  // a future mtime would count on every read
    }

    static void callback(ConstFSEventStreamRef, void* info, size_t count, void* paths, const FSEventStreamEventFlags* flags, const FSEventStreamEventId* ids) {
        auto* self = static_cast<Watcher*>(info);
        auto** list = static_cast<char**>(paths);
        // Item events that change content or names. Attribute-only events (inode metadata such as
        // atime, xattrs, owner) are ignored, as IN_ATTRIB is on Linux: reading a file can cause them.
        const FSEventStreamEventFlags itemFlags = kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRemoved |
                                                  kFSEventStreamEventFlagItemRenamed | kFSEventStreamEventFlagItemModified;
        const FSEventStreamEventFlags anyItem = itemFlags | kFSEventStreamEventFlagItemInodeMetaMod | kFSEventStreamEventFlagItemXattrMod |
                                                kFSEventStreamEventFlagItemChangeOwner | kFSEventStreamEventFlagItemFinderInfoMod;
        for (size_t i = 0; i < count; ++i) {
            if (ids[i] <= self->startId) continue;
            if (flags[i] & kFSEventStreamEventFlagRootChanged) { self->restart = true; self->markFull(); return; }
            const FSEventStreamEventFlags lost = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                                                 kFSEventStreamEventFlagKernelDropped;
            if (flags[i] & lost) { self->markFull(); return; }
            if ((flags[i] & anyItem) && !(flags[i] & itemFlags) &&
                !((flags[i] & kFSEventStreamEventFlagItemIsFile) && modifiedJustNow(list[i]))) continue;  // a directory's fresh mtime would force a full round
            const auto path = std::filesystem::path(list[i]).lexically_normal();
            const std::string text = path.string();
            if (std::find(self->files.begin(), self->files.end(), text) != self->files.end()) { self->markFull(); return; }
            const auto name = path.filename().string();
            if (name == ".gitignore" || name == ".scoutignore") { self->ruleCache.clear(); self->restart = true; self->markFull(); return; }
            if (!self->relevant(text)) continue;
            if (self->ignoredInTree(path)) continue;
            // Directories (and events FSEvents could not attribute to a file) need a full round.
            if ((flags[i] & kFSEventStreamEventFlagItemIsDir) || !(flags[i] & kFSEventStreamEventFlagItemIsFile)) self->markFull();
            else self->markFile(text);
        }
    }
#endif
};

// Decides, each poll, whether a watch round must run.
class Gate {
public:
    bool shouldScan(const std::string& backend, const Target& target) {
        const auto now = std::chrono::steady_clock::now();
        changedFiles.clear();  // only an event-driven decision below lists files
        if (backend == "poll") { watcher.stop(); return true; }
        const bool targetChanged = target != watched;
        if (targetChanged) unavailable = false;
        if (unavailable) { pending = false; return true; }  // "auto" fell back to polling for this root
        if (!watcher.isActive() || targetChanged || watcher.needsRestart()) {
            watched = target;
            const auto started = watcher.start(target, backend == "events");
            if (started != Watcher::Start::Ok) {
                if (backend == "events") throw std::runtime_error("Filesystem events are not available here; use --watch-backend poll");
                unavailable = true;  // includes network and FUSE filesystems
                return true;
            }
            lastFull = now; pending = false;
            return true;  // the first round after (re)starting always runs
        }
        if (pending) { pending = false; watcher.consumeChanges(); return true; }
        if (watcher.consumeChanges(&changedFiles)) {
            if (now - lastFull >= std::chrono::seconds(30)) changedFiles.clear();  // reconcile instead
            if (changedFiles.empty()) lastFull = now;
            return true;
        }
        if (now - lastFull >= std::chrono::seconds(30)) { lastFull = now; return true; }  // periodic reconciliation
        return false;
    }
    // After shouldScan returned true: the files the round may limit itself to, spelled from
    // `root` the way collectFiles spells them, or false when the round must be full.
    bool changedPaths(const std::string& root, std::vector<std::string>& out) {
        out.clear();
        if (changedFiles.empty() || !watcher.isActive()) return false;
        const std::string& real = watcher.realRoot();
        for (const auto& path : changedFiles) {
            if (path.size() <= real.size() + 1 || path.compare(0, real.size(), real) != 0 || (real != "/" && path[real.size()] != '/')) return false;
            out.push_back(joinPath(root, path.substr(real == "/" ? 1 : real.size() + 1)));
        }
        changedFiles.clear();
        return true;
    }
    // Sleeps until the next round is due: up to `ms`, but with events a relevant change wakes
    // it early, after a short debounce so an editor's save burst becomes one round. Rounds start
    // at least min(ms, 100 ms) apart, so a process writing into the tree in a loop costs at most
    // a few cheap rounds a second.
    void pause(size_t ms, const volatile std::sig_atomic_t& running) {
        const auto began = std::chrono::steady_clock::now();
        const auto deadline = began + std::chrono::milliseconds(ms);
        const auto earliest = began + std::chrono::milliseconds(std::min<size_t>(ms, kMinGapMs));
        while (running) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return;
            const int slice = int(std::min<long long>(left, 50));  // keep honouring the stop flag
            if (watcher.isActive() && !pending) {
                if (watcher.waitForChange(slice)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(kDebounceMs));
                    while (running && std::chrono::steady_clock::now() < earliest) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    return;
                }
            } else std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        }
    }
    static constexpr int kDebounceMs = 20;
    static constexpr size_t kMinGapMs = 100;

    // The next call scans regardless of events (a round failed or the user asked to refresh).
    void requestScan() { pending = true; changedFiles.clear(); }
    bool usingEvents() const { return watcher.isActive(); }

private:
    Watcher watcher;
    Target watched;
    std::vector<std::string> changedFiles;  // from the last event-driven decision
    bool pending = false, unavailable = false;
    std::chrono::steady_clock::time_point lastFull{};
};

}  // namespace fswatch

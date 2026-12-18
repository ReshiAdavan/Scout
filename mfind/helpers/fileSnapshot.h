#pragma once
#include <algorithm>
#include "../core/parallel.h"
// One coherent read of a file. Hashing, matching, word checks, line numbers and
// UTF-16 ranges all come from this single buffer. See docs/changes/SC-26.md.
#include "scanError.h"
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// Identity of a file version without reading it. ctime is included because a user can
// restore mtime after an edit but cannot restore ctime.
struct FileStat {
    uint64_t device = 0, inode = 0, size = 0;
    int64_t mtimeSec = 0, mtimeNsec = 0, ctimeSec = 0, ctimeNsec = 0;
    bool operator==(const FileStat& o) const {
        return device == o.device && inode == o.inode && size == o.size && mtimeSec == o.mtimeSec &&
               mtimeNsec == o.mtimeNsec && ctimeSec == o.ctimeSec && ctimeNsec == o.ctimeNsec;
    }
    bool valid() const { return inode != 0 || size != 0 || mtimeSec != 0; }
};

inline FileStat fileStat(const struct stat& st) {
    FileStat f;
    f.device = uint64_t(st.st_dev); f.inode = uint64_t(st.st_ino); f.size = uint64_t(st.st_size);
#ifdef __APPLE__
    f.mtimeSec = st.st_mtimespec.tv_sec; f.mtimeNsec = st.st_mtimespec.tv_nsec;
    f.ctimeSec = st.st_ctimespec.tv_sec; f.ctimeNsec = st.st_ctimespec.tv_nsec;
#else
    f.mtimeSec = st.st_mtim.tv_sec; f.mtimeNsec = st.st_mtim.tv_nsec;
    f.ctimeSec = st.st_ctim.tv_sec; f.ctimeNsec = st.st_ctim.tv_nsec;
#endif
    return f;
}

// A stat taken around a read cannot vouch for the content if the file can still change within
// the same timestamp tick (coarse clocks: HFS+ 1 s, FAT 2 s, older Linux kernels one jiffy).
// Like git's "racily clean" index entries, such a stat is not stored; the file is hashed again
// on the next round, and is trusted once its mtime is safely in the past.
inline FileStat trustedStat(const FileStat& st, std::chrono::system_clock::time_point readStart) {
    const int64_t start = std::chrono::duration_cast<std::chrono::nanoseconds>(readStart.time_since_epoch()).count();
    // ctime too: it catches a rewrite whose mtime was restored (cp -p, rsync -t).
    const int64_t changed = std::max(st.mtimeSec * 1000000000LL + st.mtimeNsec, st.ctimeSec * 1000000000LL + st.ctimeNsec);
    return changed >= start - 2000000000LL ? FileStat{} : st;
}

// stat() without reading. Throws RetryScan if the file vanished.
inline FileStat statFile(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) throw RetryScan("File disappeared during scan: " + path);
        throw std::runtime_error("Cannot read: " + path);
    }
    return fileStat(st);
}

// Reads the whole file into `buffer` (reusing its capacity). Throws RetryScan if the
// file disappears or its size/modification time changes while it is being read.
inline FileStat readSnapshot(const std::string& path, std::string& buffer, size_t threads = 1) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) throw RetryScan("File disappeared during scan: " + path);
        throw std::runtime_error("Cannot read: " + path);
    }
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    struct stat before{};
    if (::fstat(fd, &before) != 0) throw std::runtime_error("Cannot read: " + path);
    buffer.resize(static_cast<size_t>(before.st_size));
    size_t filled = 0;
    // Large files: read 1 MiB blocks in parallel with pread. Any short read means the file
    // changed under us, which the size/mtime check below would report anyway.
    if (threads > 1 && buffer.size() > 4 * kFingerprintBlock) {
        const size_t blocks = (buffer.size() + kFingerprintBlock - 1) / kFingerprintBlock;
        parallelFor(blocks, threads, [&](size_t b) {
            const size_t start = b * kFingerprintBlock, length = std::min(kFingerprintBlock, buffer.size() - start);
            for (size_t done = 0; done < length;) {
                const ssize_t n = ::pread(fd, &buffer[start + done], length - done, off_t(start + done));
                if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("Read failed: " + path); }
                if (n == 0) throw RetryScan("File changed during scan: " + path);
                done += size_t(n);
            }
        });
        filled = buffer.size();
        if (::lseek(fd, off_t(filled), SEEK_SET) < 0) throw std::runtime_error("Read failed: " + path);
    }
    for (;;) {
        // At the expected size, probe for end of file on the stack: growing the buffer here would
        // reallocate and copy the whole file just to read zero bytes.
        char probe[4096];
        const bool atSize = filled == buffer.size();
        const ssize_t n = atSize ? ::read(fd, probe, sizeof probe) : ::read(fd, &buffer[filled], buffer.size() - filled);
        if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("Read failed: " + path); }
        if (n == 0) break;
        if (atSize) buffer.append(probe, size_t(n));  // file grew, or size unknown (pipes, /proc)
        filled += static_cast<size_t>(n);
    }
    buffer.resize(filled);
    struct stat after{};
    if (::fstat(fd, &after) != 0) throw std::runtime_error("Cannot read: " + path);
    if (after.st_size != before.st_size || static_cast<size_t>(after.st_size) != filled ||
        after.st_mtime != before.st_mtime ||
#ifdef __APPLE__
        after.st_mtimespec.tv_nsec != before.st_mtimespec.tv_nsec
#else
        after.st_mtim.tv_nsec != before.st_mtim.tv_nsec
#endif
        ) throw RetryScan("File changed during scan: " + path);
    return fileStat(after);
}

#pragma once
// One coherent read of a file. Hashing, matching, word checks, line numbers and
// UTF-16 ranges all come from this single buffer. See docs/changes/SC-26.md.
#include "scanError.h"
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

inline uint64_t fingerprintBytes(const char* data, size_t size) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) { hash ^= static_cast<unsigned char>(data[i]); hash *= 1099511628211ULL; }
    return hash;
}

// Reads the whole file into `buffer` (reusing its capacity). Throws RetryScan if the
// file disappears or its size/modification time changes while it is being read.
inline void readSnapshot(const std::string& path, std::string& buffer) {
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
    for (;;) {
        if (filled == buffer.size()) buffer.resize(buffer.size() + 65536);  // file grew, or size unknown
        const ssize_t n = ::read(fd, &buffer[filled], buffer.size() - filled);
        if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("Read failed: " + path); }
        if (n == 0) break;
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
}

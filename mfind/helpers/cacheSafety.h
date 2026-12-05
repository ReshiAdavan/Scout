#pragma once
// Guards for --cache destinations. A snapshot write replaces its destination,
// so the destination must never be a user file (keywords, config or searched
// input). See docs/changes/SC-23.md.
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/stat.h>

namespace cachesafety {

// Every Scout snapshot (current or legacy) starts with this prefix.
inline bool looksLikeSnapshot(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    char magic[5] = {};
    return in.read(magic, sizeof magic) && std::string(magic, sizeof magic) == "SCOUT";
}

// Same inode on the same device: catches symlinks, hard links and ../ aliases.
inline bool sameFile(const std::filesystem::path& a, const std::filesystem::path& b) {
    struct stat sa{}, sb{};
    if (::stat(a.c_str(), &sa) != 0 || ::stat(b.c_str(), &sb) != 0) return false;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

struct FileId { dev_t device; ino_t inode; };
inline bool fileId(const std::filesystem::path& path, FileId& id) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return false;
    id = {st.st_dev, st.st_ino}; return true;
}

inline std::filesystem::path resolved(const std::filesystem::path& path) {
    std::error_code error;
    auto result = std::filesystem::weakly_canonical(std::filesystem::absolute(path), error);
    return error ? std::filesystem::absolute(path).lexically_normal() : result;
}

// Throws if writing a snapshot to `cache` could damage a user file.
// `protectedFiles` are inputs Scout reads (keywords, config).
inline void validateDestination(const std::string& cache, const std::vector<std::string>& protectedFiles) {
    if (cache.empty()) return;
    const std::filesystem::path path(cache);
    const auto target = resolved(path);
    for (const auto& file : protectedFiles) {
        if (file.empty()) continue;
        if (sameFile(path, file) || target == resolved(file))
            throw std::runtime_error("Refusing to use an input file as the cache: " + cache);
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || status.type() == std::filesystem::file_type::not_found) {
        if (std::filesystem::is_directory(path.parent_path().empty() ? "." : path.parent_path(), error) || !std::filesystem::exists(path.parent_path(), error)) return;
        throw std::runtime_error("Cache parent is not a directory: " + cache);
    }
    if (status.type() == std::filesystem::file_type::symlink)
        throw std::runtime_error("Refusing to replace a symbolic link with the cache: " + cache);
    if (status.type() != std::filesystem::file_type::regular)
        throw std::runtime_error("Cache path is not a regular file: " + cache);
    if (!looksLikeSnapshot(path))
        throw std::runtime_error("Refusing to overwrite a file that is not a Scout cache: " + cache);
}

}  // namespace cachesafety

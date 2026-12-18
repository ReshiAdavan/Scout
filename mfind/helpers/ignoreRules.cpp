#include "ignoreRules.h"
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

// Joins like std::filesystem::path::operator/ for a relative child name.
std::string joinPath(const std::string& dir, const std::string& name) {
    std::string path = dir;
    if (!path.empty() && path.back() != '/') path += '/';
    return path += name;
}

namespace {
std::string globRegex(const std::string& glob) {
    std::string result;
    for (size_t i = 0; i < glob.size(); ++i) {
        const char ch = glob[i];
        if (ch == '*') {
            if (i + 1 < glob.size() && glob[i + 1] == '*') {
                ++i;
                if (i + 1 < glob.size() && glob[i + 1] == '/') { ++i; result += "(?:.*/)?"; }
                else result += ".*";
            } else result += "[^/]*";
        } else if (ch == '?') result += "[^/]";
        else if (ch == '[') {
            auto end = glob.find(']', i + 1);
            if (end == std::string::npos) { result += "\\["; continue; }
            result += '[';
            size_t j = i + 1;
            if (glob[j] == '!') { result += '^'; ++j; }
            result += glob.substr(j, end - j) + ']'; i = end;
        } else {
            char literal = ch;
            if (ch == '\\' && i + 1 < glob.size()) literal = glob[++i];
            if (std::string(".^$|()[]{}+*?\\").find(literal) != std::string::npos) result += '\\';
            result += literal;
        }
    }
    return result;
}
// Hands ignore rules absolute paths, so matching never asks for the working directory.
void walk(const std::string& dir, const std::filesystem::path& absoluteDir, IgnoreRules rules,
          const IgnoreRules& overrides, std::vector<std::string>& files) {
    rules.loadFromFile(joinPath(dir, ".gitignore"));
    std::vector<std::pair<std::string, bool>> children;  // name, is directory
    {
        DIR* stream = ::opendir(dir.c_str());
        if (!stream) throw std::filesystem::filesystem_error("Cannot open directory", dir, std::error_code(errno, std::generic_category()));
        struct Closer { DIR* d; ~Closer() { ::closedir(d); } } closer{stream};
        // readdir returns null both at the end and on error; only errno tells them apart.
        for (;;) {
            errno = 0;
            const dirent* entry = ::readdir(stream);
            if (!entry) {
                if (errno) throw std::filesystem::filesystem_error("Cannot read directory", dir, std::error_code(errno, std::generic_category()));
                break;
            }
            const char* name = entry->d_name;
            if (!std::strcmp(name, ".") || !std::strcmp(name, "..")) continue;
            if (!std::strcmp(name, ".git") || !std::strcmp(name, ".cache") || !std::strcmp(name, ".match_index")) continue;
            const unsigned char type = entryType(::dirfd(stream), dir, name, entry->d_type);
            if (type == DT_DIR || type == DT_REG) children.emplace_back(name, type == DT_DIR);
        }
    }
    for (const auto& child : children) {
        if (!rules.empty() || !overrides.empty()) {
            const auto absolute = absoluteDir / child.first;
            if (rules.shouldIgnore(absolute, child.second) || overrides.shouldIgnore(absolute, child.second)) continue;
        }
        if (child.second) walk(joinPath(dir, child.first), absoluteDir / child.first, rules, overrides, files);
        else files.push_back(joinPath(dir, child.first));
    }
}
}
void IgnoreRules::loadFromFile(const std::string& path) {
    std::ifstream file(path);
    if (!file) return;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        while (!line.empty() && line.back() == ' ' && (line.size() < 2 || line[line.size()-2] != '\\')) line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const bool negate = line.front() == '!';
        if (negate) line.erase(0, 1);
        const bool directory = !line.empty() && line.back() == '/';
        if (directory) line.pop_back();
        bool anchored = !line.empty() && line.front() == '/';
        if (anchored) line.erase(0, 1);
        anchored = anchored || line.find('/') != std::string::npos;
        if (line.empty()) continue;
        const std::string regex = (anchored ? "^" : "(?:^|.*/)") + globRegex(line) + "$";
        try {
            rules.push_back({std::filesystem::absolute(path).parent_path().lexically_normal(),
                             std::regex(regex), negate, directory});
        } catch (const std::regex_error&) {
            throw std::runtime_error("Invalid ignore pattern in " + path + ": " + line);
        }
    }
}
bool IgnoreRules::shouldIgnore(const std::filesystem::path& path) const {
    if (rules.empty()) return false;
    const auto absolute = std::filesystem::absolute(path).lexically_normal();
    return shouldIgnore(absolute, std::filesystem::is_directory(absolute));
}
bool IgnoreRules::shouldIgnore(const std::filesystem::path& absolute, bool isDirectoryPath) const {
    bool ignored = false;
    for (const auto& rule : rules) {
        const auto relative = absolute.lexically_relative(rule.base);
        if (relative.empty() || *relative.begin() == "..") continue;
        std::string prefix;
        for (auto it = relative.begin(); it != relative.end(); ++it) {
            if (!prefix.empty()) prefix += '/';
            prefix += it->string();
            const bool ancestor = std::next(it) != relative.end();
            const bool isDirectory = ancestor || isDirectoryPath;
            if ((!rule.directory || isDirectory) && std::regex_match(prefix, rule.pattern)) ignored = !rule.negate;
        }
    }
    return ignored;
}
std::vector<std::string> collectFiles(const std::filesystem::path& root, const IgnoreRules& overrides) {
    std::error_code error;
    if (!std::filesystem::exists(root, error)) throw std::runtime_error("No such directory: " + root.string());
    if (!std::filesystem::is_directory(root, error)) throw std::runtime_error("Not a directory: " + root.string());
    std::vector<std::string> files;
    walk(root.string(), std::filesystem::absolute(root).lexically_normal(), IgnoreRules(), overrides, files);
    std::sort(files.begin(), files.end());
    return files;
}

unsigned char entryType(int dirFd, const std::string& dir, const char* name, unsigned char type) {
    if (type != DT_UNKNOWN) return type;
    struct stat st{};
    if (::fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        throw std::filesystem::filesystem_error("Cannot stat", joinPath(dir, name), std::error_code(errno, std::generic_category()));
    return S_ISLNK(st.st_mode) ? DT_LNK : S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : DT_UNKNOWN;
}

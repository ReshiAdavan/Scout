#ifndef IGNORE_RULES_H
#define IGNORE_RULES_H
#include <filesystem>
#include <regex>
#include <string>
#include <vector>
class IgnoreRules {
    struct Rule {
        std::filesystem::path base;
        std::regex pattern;
        bool negate;
        bool directory;
    };
    std::vector<Rule> rules;
public:
    void loadFromFile(const std::string& path = ".scoutignore");
    bool shouldIgnore(const std::filesystem::path& path) const;
    // `absolute` must be absolute and lexically normal; `isDirectory` says what it names.
    bool shouldIgnore(const std::filesystem::path& absolute, bool isDirectory) const;
    bool empty() const { return rules.empty(); }
};
// Traversal copies rules into each subtree, so nested .gitignore rules remain scoped.
// dir/name, spelled the way collectFiles spells the paths it lists.
std::string joinPath(const std::string& dir, const std::string& name);
std::vector<std::string> collectFiles(const std::filesystem::path& root,
                                     const IgnoreRules& overrides = IgnoreRules());
// An entry's type from readdir's d_type, asking the filesystem only when it reports DT_UNKNOWN.
// Throws filesystem_error if the entry cannot be stat-ed, including when it vanished (ENOENT).
unsigned char entryType(int dirFd, const std::string& dir, const char* name, unsigned char type);
#endif

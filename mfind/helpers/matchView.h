#pragma once
#include "../core/match.h"
#include <map>
// Match-mode selection over one file's matches sorted by start, then longest first.
struct Selection {
    bool perStart;
    bool first = true;
    size_t lastStart = 0, end = 0;
    bool keep(size_t start, size_t length) {
        if (!first && (perStart ? start == lastStart : start < end)) return false;
        first = false; lastStart = start; end = start + length;
        return true;
    }
};

inline std::vector<Match> selectMatches(std::vector<Match> matches, const std::string& mode,
                                       const std::vector<std::string>& keywords) {
    if (mode == "all") return matches;
    std::map<std::string, size_t> order;
    for (size_t i = 0; i < keywords.size(); ++i) order.emplace(keywords[i], i);
    std::stable_sort(matches.begin(), matches.end(), [&](const Match& a, const Match& b) {
        if (a.file != b.file) return a.file < b.file;
        if (a.byteOffset != b.byteOffset) return a.byteOffset < b.byteOffset;
        if (matchLength(a) != matchLength(b)) return matchLength(a) > matchLength(b);
        return order.at(a.keyword) < order.at(b.keyword);
    });
    std::vector<Match> selected;
    const bool perStart = mode == "longest-per-start";
    Selection selection{perStart};
    const std::string* file = nullptr;
    for (const auto& match : matches) {
        if (!file || match.file != *file) { selection = Selection{perStart}; file = &match.file; }
        if (selection.keep(match.byteOffset, matchLength(match))) selected.push_back(match);
    }
    return selected;
}

#pragma once
#include "output.h"
#include <map>
inline bool sameExport(const Match& a, const Match& b) { return exportedFields(a) == exportedFields(b); }
inline void printChanges(const std::vector<Match>& previous, const std::vector<Match>& current,
                         const Options& options) {
    // Full exported value is the identity: changed labels/context produce remove/add.
    // Files whose records are unchanged contribute the same identities to both sides, so when
    // both lists are grouped by file (as rounds produce them) only differing files are
    // serialized. Events are still ordered by identity, removals first.
    const auto grouped = [](const std::vector<Match>& list) {
        for (size_t i = 1; i < list.size(); ++i) if (list[i].file < list[i - 1].file) return false;
        return true;
    };
    std::vector<const Match*> left, right;
    if (grouped(previous) && grouped(current)) {
        size_t i = 0, j = 0;
        while (i < previous.size() || j < current.size()) {
            const std::string& file = j == current.size() || (i < previous.size() && previous[i].file < current[j].file) ? previous[i].file : current[j].file;
            size_t ie = i, je = j;
            while (ie < previous.size() && previous[ie].file == file) ++ie;
            while (je < current.size() && current[je].file == file) ++je;
            bool same = ie - i == je - j;
            for (size_t k = 0; same && k < ie - i; ++k) same = sameExport(previous[i + k], current[j + k]);
            if (!same) {
                for (size_t k = i; k < ie; ++k) left.push_back(&previous[k]);
                for (size_t k = j; k < je; ++k) right.push_back(&current[k]);
            }
            i = ie; j = je;
        }
    } else {
        for (const auto& match : previous) left.push_back(&match);
        for (const auto& match : current) right.push_back(&match);
    }
    std::map<std::string, const Match*> before, after;
    for (const auto* match : left) before.emplace(matchJson(*match), match);
    for (const auto* match : right) after.emplace(matchJson(*match), match);
    auto emit = [&](const char* action, const std::pair<const std::string, const Match*>& entry) {
        if (options.format == "jsonl") std::cout << "{\"event\":" << jsonString(action) << ",\"match\":" << entry.first << "}\n";
        else { std::cout << (std::string(action) == "added" ? "+ " : "- "); printResults({*entry.second}, options); }
    };
    for (const auto& entry : before) if (!after.count(entry.first)) emit("removed", entry);
    for (const auto& entry : after) if (!before.count(entry.first)) emit("added", entry);
    std::cout.flush();
}

#pragma once
#include "output.h"
#include "../core/searchSession.h"
#include <map>
#include <set>
// Whether a file containing the ids for which has(id) is true passes --require-all / --require-any.
template <class Has>
bool passesRequired(const Options& options, Has&& has) {
    if (!options.requireAll.empty()) {
        for (const auto& id : options.requireAll) if (!has(id)) return false;
        return true;
    }
    if (options.requireAny.empty()) return true;
    for (const auto& id : options.requireAny) if (has(id)) return true;
    return false;
}

inline std::vector<Match> queryFiles(std::vector<Match> matches, const Options& options,
                                      const std::vector<std::string>& words) {
    std::set<std::string> known;
    if (options.rules.empty()) known.insert(words.begin(), words.end());
    else for (const auto& rule : options.rules) known.insert(rule.id);
    const auto& required = options.requireAll.empty() ? options.requireAny : options.requireAll;
    for (const auto& id : required) if (!known.count(id)) throw std::runtime_error("Unknown query keyword ID: " + id);
    if (required.empty()) return matches;
    std::map<std::string, std::set<std::string>> found;
    for (const auto& match : matches) found[match.file].insert(match.id.empty() ? match.keyword : match.id);
    std::set<std::string> accepted;
    for (const auto& file : found)
        if (passesRequired(options, [&](const std::string& id) { return file.second.count(id) > 0; })) accepted.insert(file.first);
    std::vector<Match> result;
    for (const auto& match : matches) if (accepted.count(match.file)) result.push_back(match);
    return result;
}
// Per-run match counts behind --stats: records, per-file records, per keyword (or rule ID)
// records and the number of files containing it.
struct StatisticsTotals {
    size_t occurrences = 0;
    std::map<std::string, size_t> files, keywords, keywordFiles;
};
inline void printStatisticsTotals(const StatisticsTotals& totals, const SearchSession& session, double elapsedMs) {
    std::cerr << "{\"statistics\":{\"occurrences\":" << totals.occurrences << ",\"matchingFiles\":" << totals.files.size()
              << ",\"oversizedFiles\":" << session.oversizedFiles.size() << ",\"readFiles\":" << session.readFiles << ",\"readBytes\":" << session.readBytes << ",\"scannedFiles\":" << session.scannedFiles << ",\"cacheHits\":" << session.cacheHits
              << ",\"retainedIndexBytes\":" << session.retainedBytes << ",\"evictedFiles\":" << session.evictedFiles
              << ",\"scannedBytes\":" << session.scannedBytes << ",\"listedFiles\":" << session.listedFiles << ",\"elapsedMs\":" << elapsedMs << ",\"files\":{";
    bool first = true;
    for (const auto& file : totals.files) { if (!first) std::cerr << ','; first = false; std::cerr << jsonString(file.first) << ':' << file.second; }
    std::cerr << "},\"keywords\":{"; first = true;
    for (const auto& keyword : totals.keywords) {
        if (!first) std::cerr << ','; first = false;
        const auto files = totals.keywordFiles.find(keyword.first);
        std::cerr << jsonString(keyword.first) << ":{\"occurrences\":" << keyword.second << ",\"files\":" << (files == totals.keywordFiles.end() ? 0 : files->second) << '}';
    }
    std::cerr << "}}}\n";
}
inline void printStatistics(const std::vector<Match>& matches, const Options& options,
                            const std::vector<std::string>& words, const SearchSession& session, double elapsedMs) {
    StatisticsTotals totals;
    std::map<std::string, std::set<std::string>> keywordFiles;
    if (options.rules.empty()) for (const auto& word : words) totals.keywords[word] = 0;
    else for (const auto& rule : options.rules) totals.keywords[rule.id] = 0;
    for (const auto& match : matches) {
        const auto id = match.id.empty() ? match.keyword : match.id;
        ++totals.files[match.file]; ++totals.keywords[id]; keywordFiles[id].insert(match.file);
    }
    totals.occurrences = matches.size();
    for (const auto& entry : keywordFiles) totals.keywordFiles[entry.first] = entry.second.size();
    printStatisticsTotals(totals, session, elapsedMs);
}

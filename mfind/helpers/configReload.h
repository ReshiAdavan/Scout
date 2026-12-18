#pragma once
// Loading and comparing complete search configurations. See docs/changes/SC-24.md.
#include "../core/searchSession.h"
#include "cli.h"
#include <set>
#include <sstream>
#include <chrono>
#include <iostream>
#include <thread>
#include "matchView.h"
#include "statistics.h"

struct Config {
    Options options;
    std::vector<std::string> words;
};

// Parses arguments, applies the profile and reads keywords as one unit.
// `reload` rejects an empty keyword list, which usually means a file is mid-write.
inline Config loadConfig(int argc, char** argv, bool reload) {
    Config config;
    config.options = parseOptions(argc, argv);
    if (config.options.rules.empty()) config.words = loadKeywords(config.options.keywords);
    else {
        std::set<std::string> seen;
        for (const auto& rule : config.options.rules) if (seen.insert(rule.pattern).second) config.words.push_back(rule.pattern);
    }
    if (reload && config.words.empty()) throw std::runtime_error("Keyword list is empty: " + config.options.keywords);
    return config;
}

// Everything a reload can change: profile settings and the keyword list.
inline std::string configKey(const Config& config) {
    const auto& o = config.options;
    std::ostringstream key;
    key << std::quoted(o.root) << ' ' << std::quoted(o.matchMode) << ' ' << o.ignoreCase << o.wholeWord << ' ' << o.tokenizer << o.subword;
    for (const auto& e : o.extensions) key << " e" << std::quoted(e);
    for (const auto& r : o.rules) key << " r" << std::quoted(r.id) << std::quoted(r.tag) << std::quoted(r.pattern);
    for (const auto& w : config.words) key << " w" << std::quoted(w);
    return key.str();
}

enum class Reload { Failed, Unchanged, Changed };

// Watch-style transactional reload of arguments, profile and keywords. A changed candidate
// replaces `active` only when it loads completely and reads identically after a short settle.
// Load failures keep `active` and are reported once per distinct error via `report`.
template <class Report>
inline Reload reloadConfig(int argc, char** argv, Config& active, std::string& error, Report&& report) {
    try {
        Config candidate = loadConfig(argc, argv, true);
        if (configKey(candidate) == configKey(active)) return Reload::Unchanged;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Config confirm = loadConfig(argc, argv, true);
        if (configKey(confirm) != configKey(candidate)) return Reload::Unchanged;  // still being written
        active = std::move(confirm);
        return Reload::Changed;
    } catch (const std::exception& failure) {
        if (error != failure.what()) { report(std::string("keeping last valid configuration: ") + failure.what()); error = failure.what(); }
        return Reload::Failed;
    }
}

// One search round: scan, priority selection, profile labels and file predicates.
inline std::vector<Match> runRound(SearchSession& session, const Config& config) {
    const auto& options = config.options;
    auto matches = selectMatches(session.scan(options, config.words), options.matchMode, config.words);
    if (!options.rules.empty()) {
        std::vector<Match> labeled;
        for (const auto& match : matches) for (const auto& rule : options.rules) if (rule.pattern == match.keyword) {
            auto copy = match; copy.id = rule.id; copy.tag = rule.tag; labeled.push_back(std::move(copy));
        }
        matches = std::move(labeled);
    }
    return queryFiles(std::move(matches), options, config.words);
}

// A reload is committed only after a full round succeeds with it. If the new configuration
// fails in a way loading cannot detect (missing root, unknown query ID, unusable cache path,
// oversized keyword set), the previous configuration is restored and used for this round.
// Filesystem races (RetryScan) propagate so the caller can retry.
template <class Report>
inline std::vector<Match> reloadAndRun(int argc, char** argv, SearchSession& session, Config& active,
                                       std::string& error, bool firstRound, Report&& report) {
    if (firstRound) return runRound(session, active);
    Config previous = active;
    const Reload reload = reloadConfig(argc, argv, active, error, report);
    if (reload != Reload::Changed) {
        auto matches = runRound(session, active);
        if (reload == Reload::Unchanged && !error.empty()) { report("configuration recovered"); error.clear(); }
        return matches;
    }
    try {
        auto matches = runRound(session, active);
        if (!error.empty()) { report("configuration recovered"); error.clear(); }
        return matches;
    } catch (const RetryScan&) {
        active = std::move(previous);  // try the change again next round
        throw;
    } catch (const std::exception& failure) {
        active = std::move(previous);
        if (error != failure.what()) { report(std::string("keeping last valid configuration: ") + failure.what()); error = failure.what(); }
        return runRound(session, active);
    }
}

#pragma once
// Loading and comparing complete search configurations. See docs/changes/SC-24.md.
#include "../core/searchSession.h"
#include "cli.h"
#include <set>
#include <sstream>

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

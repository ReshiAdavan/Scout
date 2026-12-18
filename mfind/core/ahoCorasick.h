#ifndef AHOCORASICK_H
#define AHOCORASICK_H

// Aho-Corasick matcher compiled to a dense DFA.
//
// addKeyword() grows a byte trie; build() compiles it into a flat transition
// table over byte classes, with every failure transition precomputed, so the
// scan loop is one table load per input byte and never follows a fail link.
// Matches are reported as (start offset, pattern id); pattern ids index the
// keywords in insertion order. See docs/changes/SC-25.md.

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <queue>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

class AhoCorasick {
public:
    explicit AhoCorasick(bool caseInsensitive = false) : ignoreCase(caseInsensitive) { trie.emplace_back(); }

    AhoCorasick(const AhoCorasick&) = delete;
    AhoCorasick& operator=(const AhoCorasick&) = delete;

    void addKeyword(const std::string& keyword) {
        if (keyword.empty()) return;
        uint32_t node = 0;
        for (char raw : keyword) {
            const unsigned char ch = fold(static_cast<unsigned char>(raw));
            auto found = trie[node].children.find(ch);
            if (found == trie[node].children.end()) {
                trie.emplace_back();
                found = trie[node].children.emplace(ch, static_cast<uint32_t>(trie.size() - 1)).first;
            }
            node = found->second;
        }
        trie[node].terminal.push_back(static_cast<uint32_t>(keywords.size()));
        keywords.push_back(keyword);
        maxPatternLength = std::max(maxPatternLength, keyword.size());
        built = false;
    }

    const std::vector<std::string>& getKeywords() const { return keywords; }
    size_t getMaxPatternLength() const { return maxPatternLength; }
    size_t stateCount() const { return trie.size(); }
    size_t classCount() const { return classes; }

    // Compiles the trie. Safe to call repeatedly, including after more keywords are added.
    void build() {
        // Byte classes: every distinct (folded) byte used by a pattern gets its own class;
        // all other bytes share class 0, which always leads back towards the root.
        std::array<uint16_t, 256> foldedClass{};
        classes = 1;
        for (const auto& node : trie)
            for (const auto& child : node.children)
                if (!foldedClass[child.first]) foldedClass[child.first] = static_cast<uint16_t>(classes++);
        for (int b = 0; b < 256; ++b) classOf[b] = foldedClass[fold(static_cast<unsigned char>(b))];

        const size_t states = trie.size();
        if (states > kMaxTableEntries / classes)
            throw std::runtime_error("Keyword set too large for the matcher table (" + std::to_string(states) + " states)");
        delta.assign(states * classes, 0);
        std::vector<uint32_t> fail(states, 0);
        std::vector<std::vector<uint32_t>> out(states);
        std::vector<uint32_t> order; order.reserve(states);
        std::queue<uint32_t> q;
        for (const auto& child : trie[0].children) {
            delta[foldedClass[child.first]] = child.second;
            q.push(child.second);
        }
        out[0] = trie[0].terminal;
        while (!q.empty()) {
            const uint32_t u = q.front(); q.pop();
            out[u] = trie[u].terminal;
            out[u].insert(out[u].end(), out[fail[u]].begin(), out[fail[u]].end());
            const size_t row = size_t(u) * classes, failRow = size_t(fail[u]) * classes;
            for (size_t c = 0; c < classes; ++c) delta[row + c] = delta[failRow + c];
            for (const auto& child : trie[u].children) {
                const uint16_t c = foldedClass[child.first];
                fail[child.second] = delta[failRow + c];
                delta[row + c] = child.second;
                q.push(child.second);
            }
        }
        outStart.assign(states + 1, 0);
        outIds.clear();
        for (size_t s = 0; s < states; ++s) {
            outStart[s] = static_cast<uint32_t>(outIds.size());
            outIds.insert(outIds.end(), out[s].begin(), out[s].end());
        }
        outStart[states] = static_cast<uint32_t>(outIds.size());
        built = true;
    }

    // Hot path: emit(start, patternId) for every match in data[0, size).
    // Matches are emitted in order of their end offset. If emit returns bool, false stops the scan.
    template <class Emit>
    void scan(const char* data, size_t size, Emit&& emit) const {
        if (!built) throw std::logic_error("AhoCorasick::build() must be called before scanning");
        const uint32_t* table = delta.data();
        const uint32_t* starts = outStart.data();
        const size_t width = classes;
        uint32_t state = 0;
        for (size_t i = 0; i < size; ++i) {
            state = table[size_t(state) * width + classOf[static_cast<unsigned char>(data[i])]];
            const uint32_t first = starts[state], last = starts[state + 1];
            for (uint32_t k = first; k < last; ++k) {
                const uint32_t id = outIds[k];
                using Result = decltype(emit(size_t{}, uint32_t{}));
                static_assert(std::is_void_v<Result> || std::is_same_v<Result, bool>, "emit returns void, or bool to stop");
                if constexpr (std::is_same_v<Result, bool>) {
                    if (!emit(i + 1 - keywords[id].size(), id)) return;
                } else emit(i + 1 - keywords[id].size(), id);
            }
        }
    }

    // Convenience API: (start position, matched keyword) pairs.
    std::vector<std::pair<size_t, std::string>> search(const std::string& text) const {
        std::vector<std::pair<size_t, std::string>> results;
        if (keywords.empty()) return results;
        scan(text.data(), text.size(), [&](size_t start, uint32_t id) { results.emplace_back(start, keywords[id]); });
        return results;
    }

private:
    // 64M entries (256 MiB) bounds the dense table for very large keyword sets.
    static constexpr size_t kMaxTableEntries = size_t(64) * 1024 * 1024;
    struct TrieNode {
        std::map<unsigned char, uint32_t> children;
        std::vector<uint32_t> terminal;
    };

    unsigned char fold(unsigned char c) const { return ignoreCase && c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

    bool ignoreCase;
    bool built = false;
    std::vector<TrieNode> trie;
    std::vector<std::string> keywords;
    size_t maxPatternLength = 0;
    size_t classes = 1;
    std::array<uint16_t, 256> classOf{};
    std::vector<uint32_t> delta;     // states x classes
    std::vector<uint32_t> outStart;  // states + 1 offsets into outIds
    std::vector<uint32_t> outIds;    // pattern ids, including those reached by fail links
};

#endif

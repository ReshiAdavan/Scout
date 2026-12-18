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
#include <memory>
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
            uint32_t next = 0;
            for (const auto& child : trie[node].children) if (child.first == ch) { next = child.second; break; }
            if (!next) {
                next = static_cast<uint32_t>(trie.size());
                trie[node].children.emplace_back(ch, next);
                trie.emplace_back();
            }
            node = next;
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
    //
    // States without output come first, so a state has output exactly when its row offset is at
    // least `firstOutputRow`: the scan tests for matches with one compare and no extra load.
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
        // Breadth-first order and failure links, computed on the sparse trie (no table yet).
        const auto child = [&](uint32_t u, unsigned char c) -> uint32_t {
            for (const auto& e : trie[u].children) if (e.first == c) return e.second;
            return 0;
        };
        std::vector<uint32_t> order; order.reserve(states);
        std::vector<uint32_t> fail(states, 0);
        std::vector<uint8_t> hasOutput(states, 0);
        order.push_back(0);
        hasOutput[0] = !trie[0].terminal.empty();
        for (size_t head = 0; head < order.size(); ++head) {
            const uint32_t u = order[head];
            for (const auto& e : trie[u].children) {
                const uint32_t v = e.second;
                if (u) {
                    uint32_t f = fail[u], w;
                    while (!(w = child(f, e.first)) && f) f = fail[f];
                    fail[v] = w;
                }
                hasOutput[v] = !trie[v].terminal.empty() || hasOutput[fail[v]];
                order.push_back(v);
            }
        }
        // New ids: states without output first, then states with output, each in BFS order.
        std::vector<uint32_t> rank(states);
        uint32_t id = 0;
        for (uint32_t u : order) if (!hasOutput[u]) rank[u] = id++;
        firstOutputState = id;
        for (uint32_t u : order) if (hasOutput[u]) rank[u] = id++;
        firstOutputRow = uint32_t(size_t(firstOutputState) * classes);
        startRow = uint32_t(size_t(rank[0]) * classes);
        // Rows in BFS order: a state's row is its failure state's row (already final) with its own
        // children written over it.
        // Every row is written below before it is read, so the table is allocated without a fill pass.
        delta.reset(new uint32_t[states * classes]);
        for (uint32_t u : order) {
            uint32_t* row = &delta[size_t(rank[u]) * classes];
            if (u) std::copy_n(&delta[size_t(rank[fail[u]]) * classes], classes, row);
            else std::fill_n(row, classes, startRow);
            for (const auto& e : trie[u].children) row[foldedClass[e.first]] = uint32_t(size_t(rank[e.second]) * classes);
        }
        // Outputs of output states, flat: own terminals first, then those inherited through the
        // failure link (computed in BFS order, so the failure state's list is already final).
        std::vector<std::vector<uint32_t>> out(states);
        for (uint32_t u : order) {
            if (!hasOutput[u]) continue;
            out[u] = trie[u].terminal;
            if (u && hasOutput[fail[u]]) out[u].insert(out[u].end(), out[fail[u]].begin(), out[fail[u]].end());
        }
        const size_t outputStates = states - firstOutputState;
        outStart.assign(outputStates + 1, 0);
        outIds.clear();
        std::vector<uint32_t> byRank(states);
        for (uint32_t u = 0; u < states; ++u) byRank[rank[u]] = u;
        for (size_t k = 0; k < outputStates; ++k) {
            const auto& list = out[byRank[firstOutputState + k]];
            outStart[k] = static_cast<uint32_t>(outIds.size());
            outIds.insert(outIds.end(), list.begin(), list.end());
        }
        outStart[outputStates] = static_cast<uint32_t>(outIds.size());
        built = true;
    }

    // Hot path: emit(start, patternId) for every match in data[0, size).
    // Matches are emitted in order of their end offset. If emit returns bool, false stops the scan.
    template <class Emit>
    void scan(const char* data, size_t size, Emit&& emit) const {
        if (!built) throw std::logic_error("AhoCorasick::build() must be called before scanning");
        const uint32_t* table = delta.get();
        const uint16_t* cls = classOf.data();
        const uint32_t outputRow = firstOutputRow;
        const auto* bytes = reinterpret_cast<const unsigned char*>(data);
        uint32_t row = startRow;
        for (size_t i = 0; i < size; ++i) {
            row = table[row + cls[bytes[i]]];
            if (__builtin_expect(row >= outputRow, 0)) {
                const size_t k = row / classes - firstOutputState;
                for (uint32_t o = outStart[k]; o < outStart[k + 1]; ++o) {
                    const uint32_t id = outIds[o];
                    using Result = decltype(emit(size_t{}, uint32_t{}));
                    static_assert(std::is_void_v<Result> || std::is_same_v<Result, bool>, "emit returns void, or bool to stop");
                    if constexpr (std::is_same_v<Result, bool>) {
                        if (!emit(i + 1 - keywords[id].size(), id)) return;
                    } else emit(i + 1 - keywords[id].size(), id);
                }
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
        std::vector<std::pair<unsigned char, uint32_t>> children;  // few per node: a linear search beats a map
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
    std::unique_ptr<uint32_t[]> delta;  // states x classes; each entry is the next state's row offset
    uint32_t startRow = 0, firstOutputState = 0, firstOutputRow = 0;
    std::vector<uint32_t> outStart;  // output states + 1 offsets into outIds
    std::vector<uint32_t> outIds;    // pattern ids, including those reached by fail links
};

#endif

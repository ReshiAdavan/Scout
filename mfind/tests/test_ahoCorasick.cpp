#include "test_framework.h"
#include "../core/ahoCorasick.h"
#include <algorithm>
#include <set>
#include <string>

TEST(AhoCorasick_SingleKeywordSingleMatch) {
    AhoCorasick ac;
    ac.addKeyword("foo");
    ac.build();
    auto results = ac.search("xfoox");
    EXPECT_EQ(results.size(), (size_t)1);
    EXPECT_EQ(results[0].first, (size_t)1);
    EXPECT_EQ(results[0].second, std::string("foo"));
}

TEST(AhoCorasick_NoMatch) {
    AhoCorasick ac;
    ac.addKeyword("xyz");
    ac.build();
    auto results = ac.search("abc");
    EXPECT_EQ(results.size(), (size_t)0);
}

TEST(AhoCorasick_OverlappingMatchesSameKeyword) {
    AhoCorasick ac;
    ac.addKeyword("aba");
    ac.build();
    // "abababa" contains "aba" at positions 0, 2, 4
    auto results = ac.search("abababa");
    EXPECT_EQ(results.size(), (size_t)3);
    std::set<size_t> positions;
    for (auto& [pos, _] : results) positions.insert(pos);
    EXPECT_TRUE(positions.count(0) && positions.count(2) && positions.count(4));
}

TEST(AhoCorasick_FailLinkMergesOutput) {
    // Classic Aho-Corasick example: {he, she, hers, his} on "ushers"
    AhoCorasick ac;
    ac.addKeyword("he");
    ac.addKeyword("she");
    ac.addKeyword("hers");
    ac.addKeyword("his");
    ac.build();
    auto results = ac.search("ushers");
    // Expected: she@1, he@2, hers@2
    EXPECT_EQ(results.size(), (size_t)3);
    std::set<std::pair<size_t, std::string>> got(results.begin(), results.end());
    EXPECT_TRUE(got.count({1, "she"}));
    EXPECT_TRUE(got.count({2, "he"}));
    EXPECT_TRUE(got.count({2, "hers"}));
}

TEST(AhoCorasick_AllMatchesAtSamePosition) {
    // {ab, abc, abcd} on "abcd" should emit all three since each ends at a
    // different position; current "all matches" semantics keep them all.
    AhoCorasick ac;
    ac.addKeyword("ab");
    ac.addKeyword("abc");
    ac.addKeyword("abcd");
    ac.build();
    auto results = ac.search("abcd");
    EXPECT_EQ(results.size(), (size_t)3);
}

TEST(AhoCorasick_MaxPatternLength) {
    AhoCorasick ac;
    ac.addKeyword("a");
    ac.addKeyword("hello");
    ac.addKeyword("hi");
    EXPECT_EQ(ac.getMaxPatternLength(), (size_t)5);
}

TEST(AhoCorasick_GetKeywordsReturnsInsertionOrder) {
    AhoCorasick ac;
    ac.addKeyword("first");
    ac.addKeyword("second");
    ac.addKeyword("third");
    const auto& kws = ac.getKeywords();
    EXPECT_EQ(kws.size(), (size_t)3);
    EXPECT_EQ(kws[0], std::string("first"));
    EXPECT_EQ(kws[2], std::string("third"));
}

TEST(AhoCorasick_RebuildIsIdempotent) {
    AhoCorasick ac; ac.addKeyword("he"); ac.addKeyword("she"); ac.build();
    auto expected = ac.search("she");
    for (int i = 0; i < 10; ++i) { ac.build(); EXPECT_TRUE(ac.search("she") == expected); }
    ac.addKeyword("hers"); ac.build(); EXPECT_EQ(ac.search("ushers").size(), size_t(3));
}

TEST(AhoCorasick_CaseInsensitivePreservesPatternIdentity) {
    AhoCorasick ac(true); ac.addKeyword("Foo"); ac.addKeyword("FOO"); ac.build();
    auto matches = ac.search("xfoo FOO");
    EXPECT_EQ(matches.size(), size_t(4));
    EXPECT_EQ(matches[0].first, size_t(1)); EXPECT_EQ(matches[0].second, std::string("Foo"));
}

#include <random>
// Dense-table matcher agrees with a naive search on random small alphabets,
// with and without ASCII case folding.
TEST(AhoCorasick_DenseTableMatchesNaiveSearch) {
    std::mt19937 rng(12345);
    const std::string alphabet = "abAB_-\xc3\xa9";
    auto randomString = [&](size_t length) {
        std::string s; for (size_t i = 0; i < length; ++i) s += alphabet[rng() % alphabet.size()]; return s;
    };
    auto lower = [](std::string s) { for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; };
    for (int round = 0; round < 200; ++round) {
        const bool fold = round % 2;
        AhoCorasick ac(fold);
        std::vector<std::string> words;
        for (int k = 0; k < 1 + int(rng() % 6); ++k) { words.push_back(randomString(1 + rng() % 4)); ac.addKeyword(words.back()); }
        ac.build();
        const std::string text = randomString(rng() % 200);
        std::vector<std::pair<size_t, std::string>> expected;
        for (const auto& w : words)
            for (size_t i = 0; i + w.size() <= text.size(); ++i)
                if ((fold ? lower(text.substr(i, w.size())) == lower(w) : text.compare(i, w.size(), w) == 0)) expected.emplace_back(i, w);
        auto actual = ac.search(text);
        std::sort(expected.begin(), expected.end()); std::sort(actual.begin(), actual.end());
        EXPECT_TRUE(actual == expected);
    }
}

TEST(AhoCorasick_ScanStopsWhenEmitReturnsFalse) {
    AhoCorasick ac;
    ac.addKeyword("ab");
    ac.addKeyword("b");
    ac.build();
    std::vector<std::pair<size_t, uint32_t>> seen;
    ac.scan("xabxabxab", 9, [&](size_t start, uint32_t id) { seen.emplace_back(start, id); return seen.size() < 3; });
    EXPECT_EQ(seen.size(), (size_t)3);  // "ab" at 1, "b" at 2, "ab" at 4, then stop
    size_t all = 0;
    ac.scan("xabxabxab", 9, [&](size_t, uint32_t) { ++all; });
    EXPECT_EQ(all, (size_t)6);
}

// The renumbered, premultiplied table (SC-41) reports exactly the naive occurrences, in end order.
TEST(AhoCorasick_MatchesNaiveOnRandomSets) {
    std::mt19937 rng(41);
    const std::string alphabet = "abcAB_\xff";
    for (int round = 0; round < 300; ++round) {
        const bool ignoreCase = round % 2;
        AhoCorasick ac(ignoreCase);
        std::vector<std::string> words;
        for (size_t i = 0, n = 1 + rng() % 200; i < n; ++i) {
            std::string w; for (size_t j = 0, len = 1 + rng() % 6; j < len; ++j) w += alphabet[rng() % alphabet.size()];
            words.push_back(w); ac.addKeyword(w);
        }
        ac.build();
        std::string text; for (size_t j = 0, len = rng() % 400; j < len; ++j) text += alphabet[rng() % alphabet.size()];
        const auto fold = [&](char c) { return ignoreCase && c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
        std::set<std::pair<size_t, uint32_t>> expected;
        for (uint32_t id = 0; id < words.size(); ++id)
            for (size_t s = 0; s + words[id].size() <= text.size(); ++s) {
                bool eq = true;
                for (size_t j = 0; j < words[id].size() && eq; ++j) eq = fold(text[s + j]) == fold(words[id][j]);
                if (eq) expected.emplace(s, id);
            }
        std::vector<std::pair<size_t, uint32_t>> got;
        size_t lastEnd = 0; bool ordered = true;
        ac.scan(text.data(), text.size(), [&](size_t s, uint32_t id) {
            const size_t end = s + words[id].size(); ordered = ordered && end >= lastEnd; lastEnd = end; got.emplace_back(s, id);
        });
        EXPECT_TRUE(ordered);
        EXPECT_EQ(got.size(), expected.size());
        const std::set<std::pair<size_t, uint32_t>> gotSet(got.begin(), got.end());
        EXPECT_TRUE(gotSet == expected);
    }
}

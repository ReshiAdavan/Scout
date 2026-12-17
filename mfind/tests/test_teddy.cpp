#include "test_framework.h"
#include "../core/ahoCorasick.h"
#include "../core/teddy.h"
#include <random>
#include <set>
#include <tuple>

namespace {
using Found = std::set<std::pair<size_t, uint32_t>>;
Found viaAutomaton(const std::vector<std::string>& words, bool ignoreCase, const std::string& text) {
    AhoCorasick ac(ignoreCase); for (const auto& w : words) ac.addKeyword(w); ac.build();
    Found out; ac.scan(text.data(), text.size(), [&](size_t s, uint32_t id) { out.emplace(s, id); }); return out;
}
std::vector<Teddy::Kernel> kernels() {
    std::vector<Teddy::Kernel> all{Teddy::Kernel::Scalar};
    const auto best = Teddy::detectKernel();
    if (best == Teddy::Kernel::Avx2) { all.push_back(Teddy::Kernel::Ssse3); all.push_back(Teddy::Kernel::Avx2); }
    else if (best != Teddy::Kernel::Scalar) all.push_back(best);
    return all;
}
}

// Every kernel, finished by the automaton where it hands over, reports exactly the automaton's
// occurrences (its own in start order), on random text and
// keyword sets: 1 to 64 keywords of 1 to 12 bytes, shared prefixes, case folding, and text lengths
// around the vector block sizes so tails and candidates at block edges are exercised.
TEST(Teddy_MatchesAutomatonOnRandomInput) {
    std::mt19937 rng(40);
    const std::string alphabet = "abcAB\n\xff\x80" "0_";
    size_t cases = 0;
    for (int round = 0; round < 400; ++round) {
        const bool ignoreCase = round % 3 == 0;
        std::vector<std::string> words;
        const size_t count = 1 + rng() % 64;
        for (size_t i = 0; i < count; ++i) {
            std::string w; const size_t len = 1 + rng() % (round % 4 == 0 ? 3 : 12);
            for (size_t j = 0; j < len; ++j) w += alphabet[rng() % alphabet.size()];
            words.push_back(w);
        }
        std::string text; const size_t len = rng() % 3 == 0 ? rng() % 70 : rng() % 3000;
        for (size_t j = 0; j < len; ++j) text += alphabet[rng() % alphabet.size()];
        const Found expected = viaAutomaton(words, ignoreCase, text);
        Teddy teddy; EXPECT_TRUE(teddy.build(words, ignoreCase));
        AhoCorasick ac(ignoreCase); for (const auto& w : words) ac.addKeyword(w); ac.build();
        for (auto kernel : kernels()) {
            teddy.forceKernel(kernel);
            std::vector<std::pair<size_t, uint32_t>> got;
            const size_t from = teddy.scan(text.data(), text.size(), [&](size_t s, uint32_t id) { got.emplace_back(s, id); });
            EXPECT_TRUE(std::is_sorted(got.begin(), got.end(), [](auto& a, auto& b) { return a.first < b.first; }));
            ac.scan(text.data() + from, text.size() - from, [&](size_t s, uint32_t id) { got.emplace_back(from + s, id); });
            EXPECT_TRUE(Found(got.begin(), got.end()) == expected);
            EXPECT_EQ(got.size(), expected.size());
            ++cases;
        }
    }
    EXPECT_TRUE(cases >= 400);
}

// Dense candidates or long patterns sharing a prefix make confirming cost more than the automaton.
// Teddy then stops and returns the offset to continue from: Teddy's occurrences before it plus the
// automaton's from it must be exactly the automaton's set, with nothing reported twice.
TEST(Teddy_HandsOverCostlyBuffersToTheAutomaton) {
    std::mt19937 rng(43);
    const std::string longWord = std::string(4096, 'a') + "b";
    std::vector<std::string> sharedPrefix;
    for (char c = '0'; sharedPrefix.size() < 64; ++c) sharedPrefix.push_back(std::string("aaa") + c);
    const std::vector<std::pair<std::vector<std::string>, std::string>> cases = {
        {{longWord}, std::string(1 << 20, 'a')},
        {sharedPrefix, std::string(1 << 20, 'a') + "aaa7"},
        {{"a", "b", "ab", "ba"}, [&] { std::string t(300000, 'a'); for (auto& c : t) if (rng() % 2) c = 'b'; return t; }()},
    };
    for (const auto& [words, text] : cases) {
        AhoCorasick ac(false); for (const auto& w : words) ac.addKeyword(w); ac.build();
        Teddy teddy; EXPECT_TRUE(teddy.build(words, false));
        for (auto kernel : kernels()) {
            teddy.forceKernel(kernel);
            std::vector<std::pair<size_t, uint32_t>> got;
            const size_t from = teddy.scan(text.data(), text.size(), [&](size_t s, uint32_t id) { got.emplace_back(s, id); });
            EXPECT_TRUE(from < text.size() / 4);
            for (const auto& hit : got) EXPECT_TRUE(hit.first < from);
            ac.scan(text.data() + from, text.size() - from, [&](size_t s, uint32_t id) { got.emplace_back(from + s, id); });
            const Found expected = viaAutomaton(words, false, text);
            EXPECT_TRUE(Found(got.begin(), got.end()) == expected);
            EXPECT_EQ(got.size(), expected.size());
        }
    }
    Teddy rare; EXPECT_TRUE(rare.build({"needle"}, false));
    const std::string hay = std::string(1 << 20, 'x') + "needle";
    EXPECT_EQ(rare.scan(hay.data(), hay.size(), [](size_t, uint32_t) {}), hay.size());
}

TEST(Teddy_RefusesLargeOrEmptySets) {
    Teddy teddy;
    EXPECT_FALSE(teddy.build({}, false));
    EXPECT_FALSE(teddy.build(std::vector<std::string>(65, "abc"), false));
    EXPECT_FALSE(teddy.build({"abc", ""}, false));
    EXPECT_TRUE(teddy.build({"a"}, false));
}

TEST(Teddy_StopsWhenEmitReturnsFalse) {
    Teddy teddy; EXPECT_TRUE(teddy.build({"ab"}, false));
    const std::string text(1000, 'x');
    std::string withHits = text; for (size_t i = 0; i < 1000; i += 50) withHits.replace(i, 2, "ab");
    size_t seen = 0;
    teddy.scan(withHits.data(), withHits.size(), [&](size_t, uint32_t) { return ++seen < 3; });
    EXPECT_EQ(seen, size_t(3));
}


#include "test_framework.h"
#include "../core/searchSession.h"
#include <filesystem>
#include <unistd.h>

namespace {
struct TempDir {
    std::filesystem::path path;
    TempDir() { char name[] = "/tmp/scout-test-XXXXXX"; path = mkdtemp(name); }
    ~TempDir() { std::filesystem::remove_all(path); }
};
}

// Session results equal a naive search, including matches near buffer and page boundaries.
TEST(Session_MatchesNaiveSearchAcrossBoundaries) {
    TempDir dir;
    const std::string text = std::string(4093, 'x') + "abcdefabcdef" + std::string(8190, 'a') + "foo";
    { std::ofstream out(dir.path / "a.txt"); out << text; }
    const std::vector<std::string> words = {"abc", "abcdef", "bc", "aa", "foo"};
    std::vector<std::pair<size_t, std::string>> expected;
    for (const auto& w : words) for (size_t i = 0; i + w.size() <= text.size(); ++i) if (text.compare(i, w.size(), w) == 0) expected.emplace_back(i, w);
    Options options; options.root = dir.path.string(); options.keywords = "";
    for (size_t threads : {size_t(1), size_t(4)}) {
        options.threads = threads;
        SearchSession session;
        std::vector<std::pair<size_t, std::string>> actual;
        for (const auto& m : session.scan(options, words)) actual.emplace_back(m.byteOffset, m.keyword);
        std::sort(actual.begin(), actual.end()); std::sort(expected.begin(), expected.end());
        EXPECT_TRUE(actual == expected);
    }
}

TEST(Snapshot_FingerprintDetectsSameSizeEdits) {
    TempDir dir; const auto file = (dir.path / "f").string();
    std::string buffer;
    { std::ofstream out(file); out << "foo"; }
    readSnapshot(file, buffer); const auto before = fingerprintBytes(buffer.data(), buffer.size());
    { std::ofstream out(file); out << "bar"; }
    readSnapshot(file, buffer);
    EXPECT_TRUE(fingerprintBytes(buffer.data(), buffer.size()) != before);
    EXPECT_EQ(buffer, std::string("bar"));
}

TEST(Ignore_ScopedRulesNegationAndPruning) {
    char name[] = "/tmp/scout-ignore-XXXXXX"; EXPECT_TRUE(mkdtemp(name));
    const std::filesystem::path root(name);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{root};
    std::filesystem::create_directories(root / "sub");
    std::filesystem::create_directories(root / "build" / "nested");
    { std::ofstream f(root / ".gitignore"); f << "build/\n*.log\n!important.log\n/root.txt\nspace name.txt\n"; }
    { std::ofstream f(root / "sub" / ".gitignore"); f << "secret.txt\n"; }
    for (auto file : {"root.txt", "space name.txt", "a.log", "important.log", "sub/root.txt", "sub/secret.txt", "build/nested/x.txt"}) { std::ofstream f(root / file); f << "x"; }
    auto files = collectFiles(root);
    auto contains = [&](const char* file) { return std::find(files.begin(), files.end(), (root / file).string()) != files.end(); };
    EXPECT_TRUE(contains("important.log")); EXPECT_TRUE(contains("sub/root.txt"));
    EXPECT_FALSE(contains("root.txt")); EXPECT_FALSE(contains("space name.txt"));
    EXPECT_FALSE(contains("sub/secret.txt")); EXPECT_FALSE(contains("build/nested/x.txt"));
    EXPECT_FALSE(contains("a.log"));
}

#include "../helpers/matchView.h"

TEST(MatchModes_NestedTouchingAndTies) {
    std::vector<Match> matches = {{"f",0,"ab",""},{"f",1,"bc",""},{"f",0,"abc",""},{"f",3,"ab",""}};
    std::vector<std::string> words = {"ab","bc","abc"};
    EXPECT_EQ(selectMatches(matches, "all", words).size(), size_t(4));
    auto longest = selectMatches(matches, "longest-per-start", words);
    EXPECT_EQ(longest.size(), size_t(3)); EXPECT_EQ(longest[0].keyword, std::string("abc"));
    auto left = selectMatches(matches, "leftmost-longest", words);
    EXPECT_EQ(left.size(), size_t(2)); EXPECT_EQ(left[1].byteOffset, size_t(3));
    auto tie = selectMatches({{"f",0,"FOO",""},{"f",0,"foo",""}}, "leftmost-longest", {"foo","FOO"});
    EXPECT_EQ(tie[0].keyword, std::string("foo"));
}

TEST(Snapshot_DisappearingFileIsRetryable) {
    TempDir dir; std::string buffer; bool retry = false;
    try { readSnapshot((dir.path / "missing").string(), buffer); } catch (const RetryScan&) { retry = true; }
    EXPECT_TRUE(retry);
}

// Unchanged watch rounds reuse the compiled matcher; a keyword change rebuilds it.
TEST(Session_ReusesMatcherAcrossRounds) {
    char name[] = "/tmp/scout-session-XXXXXX"; EXPECT_TRUE(mkdtemp(name));
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{name};
    { std::ofstream f(std::filesystem::path(name) / "a.txt"); f << "foo bar foo"; }
    Options options; options.root = name; options.keywords = "";
    SearchSession session;
    EXPECT_EQ(session.scan(options, {"foo"}).size(), size_t(2));
    EXPECT_EQ(session.scan(options, {"foo"}).size(), size_t(2));
    EXPECT_EQ(session.matcherBuilds, size_t(1));
    EXPECT_EQ(session.cacheHits, size_t(1));
    EXPECT_EQ(session.scan(options, {"bar"}).size(), size_t(1));
    EXPECT_EQ(session.matcherBuilds, size_t(2));
}

#include "../helpers/browse.h"
// Browse navigation crosses files, filters keep the selection, and narrow panes truncate from the left.
TEST(Browse_NavigationFilterAndFit) {
    browse::State s;
    std::vector<Match> all = {{"a.txt",0,"foo",""},{"a.txt",9,"foo",""},{"b.txt",0,"bar",""}};
    browse::update(s, all, true);
    EXPECT_EQ(s.groups.size(), size_t(2));
    browse::moveMatch(s, 1); browse::moveMatch(s, 1);
    EXPECT_EQ(s.file, size_t(1)); EXPECT_EQ(s.match, size_t(0));
    browse::moveMatch(s, -1);
    EXPECT_EQ(s.file, size_t(0)); EXPECT_EQ(s.match, size_t(1));
    for (auto k : {"/", "B", "A", "R", "\r"}) browse::handleKey(s, k);
    EXPECT_EQ(s.filter, std::string("BAR")); EXPECT_EQ(s.groups.size(), size_t(1));
    browse::handleKey(s, "\033");
    EXPECT_EQ(s.groups.size(), size_t(2)); EXPECT_EQ(s.file, size_t(1));
    EXPECT_FALSE(browse::handleKey(s, "q"));
    EXPECT_EQ(browse::fit("src/very/long/path.txt", 10), std::string("…/path.txt"));
    EXPECT_EQ(browse::displayWidth(browse::fit("ab", 5)), size_t(5));
}

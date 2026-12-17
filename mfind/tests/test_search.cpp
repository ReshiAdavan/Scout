#include "test_framework.h"
#include "../core/searchSession.h"
#include <filesystem>
#include <functional>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>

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

// Sets of up to 64 keywords of 3 bytes or more scan with the prefilter; larger sets, shorter
// keywords and SCOUT_MATCHER=dfa use the automaton alone, with the same matches.
TEST(Session_ChoosesPrefilterBySetSize) {
    TempDir dir;
    { std::ofstream f(dir.path / "a.txt"); f << "kw1 kw16 kw17"; }  // kw1 three times, kw16, kw17
    Options options; options.root = dir.path.string(); options.keywords = "";
    std::vector<std::string> words;
    for (int i = 1; i <= 17; ++i) words.push_back("kw" + std::to_string(i));
    const std::vector<std::string> small(words.begin(), words.begin() + 16);
    SearchSession session;
    EXPECT_EQ(session.scan(options, small).size(), size_t(4));
    EXPECT_TRUE(session.prefilterActive());
    EXPECT_EQ(session.scan(options, words).size(), size_t(5));
    EXPECT_TRUE(!session.prefilterActive());
    EXPECT_EQ(session.scan(options, {"kw1", "kw"}).size(), size_t(6));
    EXPECT_TRUE(!session.prefilterActive());
    ::setenv("SCOUT_MATCHER", "dfa", 1);
    SearchSession automatonOnly;
    EXPECT_EQ(automatonOnly.scan(options, small).size(), size_t(4));
    EXPECT_TRUE(!automatonOnly.prefilterActive());
    ::unsetenv("SCOUT_MATCHER");
}

#include "../helpers/watchOutput.h"
// Watch diffs skip files whose records are sameExport; any change to the exported JSON must count.
// One mutation per Match member: a member added to the struct belongs in this list.
TEST(Watch_SameExportCoversTheExportedRecord) {
    Match base{"f.txt", 10, "foo", "...foo..."};
    base.line = 2; base.column = 3; base.text = "foo"; base.startLine = 1; base.startCharacter = 2; base.endLine = 1; base.endCharacter = 5;
    const std::vector<std::function<void(Match&)>> mutations = {
        [](Match& m) { m.file = "g.txt"; }, [](Match& m) { m.byteOffset = 11; }, [](Match& m) { m.keyword = "bar"; },
        [](Match& m) { m.context = "...x..."; }, [](Match& m) { m.line = 3; }, [](Match& m) { m.column = 4; },
        [](Match& m) { m.text = "FOO"; }, [](Match& m) { m.id = "rule"; }, [](Match& m) { m.tag = "t"; },
        [](Match& m) { m.startLine = 9; }, [](Match& m) { m.startCharacter = 9; }, [](Match& m) { m.endLine = 9; },
        [](Match& m) { m.endCharacter = 9; }, [](Match& m) { m.validUtf8 = false; }, [](Match& m) { m.length = 7; }};
    for (const auto& mutate : mutations) {
        Match changed = base; mutate(changed);
        if (matchJson(changed) != matchJson(base)) EXPECT_TRUE(!sameExport(changed, base));
    }
    EXPECT_TRUE(sameExport(base, base));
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

// SC-33: the block fingerprint does not depend on the thread count, and still sees one-byte edits.
TEST(Fingerprint_IndependentOfThreads) {
    std::string data(5 * 1024 * 1024 + 123, 'a');
    for (size_t i = 0; i < data.size(); i += 4099) data[i] = char('a' + i % 26);
    const uint64_t one = fingerprintBytes(data.data(), data.size(), 1);
    EXPECT_EQ(fingerprintBytes(data.data(), data.size(), 4), one);
    data[3 * 1024 * 1024] ^= 1;
    EXPECT_TRUE(fingerprintBytes(data.data(), data.size(), 4) != one);
    EXPECT_EQ(fingerprintBytes("abc", 3, 4), fnv1a("abc", 3));  // small files keep plain FNV-1a
}

// rangeSync(s) is the first position >= s that a walk from 0 visits.
TEST(RangeSync_MatchesFullWalk) {
    const char* pieces[] = {"a", "\r\n", "\r", "\n", "\xc3\xa9", "\xe4\xb8\xad", "\xf0\x9f\x98\x80", "\xff", "\xc3", "\x80", "\xe4\xb8"};
    uint32_t seed = 7;
    for (int round = 0; round < 200; ++round) {
        std::string text;
        for (int i = 0; i < 40; ++i) { seed = seed * 1103515245u + 12345u; text += pieces[(seed >> 16) % 11]; }
        std::vector<bool> visited(text.size() + 1, false);
        RangeWalker w;
        while (w.pos < text.size()) { visited[w.pos] = true; w.advanceTo(text, w.pos + 1); }
        visited[text.size()] = true;
        for (size_t s = 0; s <= text.size(); ++s) {
            size_t expect = s; while (!visited[expect]) ++expect;
            EXPECT_EQ(rangeSync(text, s), expect);
        }
    }
}

TEST(Snapshot_RecentCtimeIsNotTrusted) {
    const auto now = std::chrono::system_clock::now();
    const int64_t seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    FileStat st; st.inode = 1; st.size = 10;
    st.mtimeSec = seconds - 3600; st.ctimeSec = seconds - 3600;
    EXPECT_TRUE(trustedStat(st, now) == st);
    st.ctimeSec = seconds;  // mtime restored into the past (cp -p, rsync -t), changed just now
    EXPECT_FALSE(trustedStat(st, now).valid());
    st.ctimeSec = seconds - 3600; st.mtimeSec = seconds;
    EXPECT_FALSE(trustedStat(st, now).valid());
}

// Every byte offset, taken modulo a slice bound, lands on or next to an ident separator at least
// once: the text repeats with a period (7) that shares no factor with most slice sizes.
TEST(Session_IdentSeamsMatchUnsplit) {
    TempDir dir;
    std::string text; for (int i = 0; i < 300; ++i) text += "ab_c-d ";
    { std::ofstream out(dir.path / "a.txt"); out << text; }
    const std::vector<std::string> words = {"ab_c-d", "abcd", "c-d", "b_c", "d ab"};
    Options options; options.root = dir.path.string(); options.keywords = ""; options.tokenizer = "ident";
    const auto key = [](const std::vector<Match>& ms) {
        std::vector<std::tuple<size_t, std::string, size_t, size_t>> out;
        for (const auto& m : ms) out.emplace_back(m.byteOffset, m.keyword, m.line, m.column);
        return out;
    };
    options.threads = 1;
    const auto whole = key(SearchSession().scan(options, words));
    EXPECT_TRUE(!whole.empty());
    for (size_t slice = 1; slice <= 64; ++slice)
        for (size_t threads : {size_t(1), size_t(4)}) {
            options.sliceBytes = slice; options.threads = threads;
            EXPECT_TRUE(key(SearchSession().scan(options, words)) == whole);
        }
}

// The POSIX walk lists what the std::filesystem walk listed, spelled the same way:
// symlinks, special files and Scout's directories are skipped, trailing slashes and "." roots kept.
TEST(Walk_MatchesFilesystemReference) {
    TempDir dir;
    const auto& root = dir.path;
    std::filesystem::create_directories(root / "a" / "b" / "c");
    std::filesystem::create_directories(root / ".git" / "objects");
    std::filesystem::create_directories(root / ".cache");
    std::filesystem::create_directories(root / "ignored");
    { std::ofstream f(root / ".gitignore"); f << "ignored/\n*.tmp\n"; }
    for (auto file : {"top.txt", "a/x.cpp", "a/b/y.tmp", "a/b/c/z", ".hidden", ".git/objects/o", ".cache/k", "ignored/i"}) { std::ofstream f(root / file); f << "x"; }
    std::filesystem::create_symlink(root / "top.txt", root / "a" / "link.txt");
    std::filesystem::create_directory_symlink(root / "a", root / "dirlink");
    mkfifo((root / "a" / "fifo").c_str(), 0600);
    const auto reference = [](const std::filesystem::path& start, bool rules = true) {
        std::vector<std::string> out;
        for (auto it = std::filesystem::recursive_directory_iterator(start); it != std::filesystem::recursive_directory_iterator(); ++it) {
            const auto name = it->path().filename().string();
            if (it->is_symlink() || name == ".git" || name == ".cache" || name == ".match_index" || (rules && name == "ignored")) { if (it->is_directory() && !it->is_symlink()) it.disable_recursion_pending(); continue; }
            if (it->is_regular_file() && (!rules || it->path().extension() != ".tmp")) out.push_back(it->path().string());
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    EXPECT_TRUE(collectFiles(root) == reference(root));
    EXPECT_TRUE(collectFiles(root.string() + "/") == reference(root.string() + "/"));
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(root / "a");
    EXPECT_TRUE(collectFiles(".") == reference(".", false));  // the root's .gitignore is above this walk
    EXPECT_TRUE(collectFiles("./b") == reference("./b", false));
    std::filesystem::current_path(cwd);
}

// A relative root and a nested .gitignore with a negation: the walk spells paths from the root as
// given and applies each directory's rules below it only.
TEST(Walk_ResolvesUnknownEntryTypes) {
    TempDir dir;
    std::filesystem::create_directories(dir.path / "d");
    { std::ofstream f(dir.path / "f"); f << "x"; }
    std::filesystem::create_symlink(dir.path / "f", dir.path / "l");
    EXPECT_EQ(::mkfifo((dir.path / "p").c_str(), 0600), 0);
    const int fd = ::open(dir.path.c_str(), O_RDONLY | O_DIRECTORY);
    const std::string base = dir.path.string();
    EXPECT_EQ(int(entryType(fd, base, "f", DT_UNKNOWN)), int(DT_REG));
    EXPECT_EQ(int(entryType(fd, base, "d", DT_UNKNOWN)), int(DT_DIR));
    EXPECT_EQ(int(entryType(fd, base, "l", DT_UNKNOWN)), int(DT_LNK));
    EXPECT_EQ(int(entryType(fd, base, "p", DT_UNKNOWN)), int(DT_UNKNOWN));
    EXPECT_EQ(int(entryType(fd, base, "f", DT_DIR)), int(DT_DIR));
    bool vanished = false;
    try { entryType(fd, base, "gone", DT_UNKNOWN); }
    catch (const std::filesystem::filesystem_error& error) { vanished = error.code() == std::errc::no_such_file_or_directory; }
    EXPECT_TRUE(vanished);
    ::close(fd);
}

TEST(Walk_RelativeRootWithNestedNegation) {
    TempDir dir;
    std::filesystem::create_directories(dir.path / "src" / "logs");
    { std::ofstream f(dir.path / "src" / "logs" / ".gitignore"); f << "*.log\n!keep.log\n"; }
    for (auto file : {"src/a.log", "src/logs/drop.log", "src/logs/keep.log", "src/logs/x.txt"}) { std::ofstream f(dir.path / file); f << "x"; }
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(dir.path);
    const std::vector<std::string> expected = {"./src/a.log", "./src/logs/.gitignore", "./src/logs/keep.log", "./src/logs/x.txt"};
    EXPECT_TRUE(collectFiles(".") == expected);
    std::filesystem::current_path(cwd);
}


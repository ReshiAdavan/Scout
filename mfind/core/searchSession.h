#pragma once
#include "match.h"
#include "ahoCorasick.h"
#include "teddy.h"
#include <cstdlib>
#include "../helpers/scanError.h"
#include "../helpers/ignoreRules.h"
#include <filesystem>
#include <dirent.h>
#include <fstream>
#include <iomanip>
#include "../helpers/cli.h"
#include "../helpers/ranges.h"
#include "../helpers/cacheSafety.h"
#include <future>
#include <map>
#include <set>
#include <tuple>
#include <unistd.h>
#include <limits>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <mutex>
#include <thread>
#include "../helpers/fileSnapshot.h"
#include "parallel.h"
#include <iterator>
#include "../helpers/tokenizers.h"
#include <cerrno>
#include <csignal>
#include <sstream>

inline std::vector<std::string> loadKeywords(const std::string& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot read keywords: " + path);
    std::vector<std::string> words; std::set<std::string> seen;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && seen.insert(line).second) words.push_back(line);
    }
    if (file.bad()) throw std::runtime_error("Cannot read keywords: " + path);
    return words;
}
// Holds SIGINT and SIGTERM until the end of a scope, then re-raises one that arrived.
struct DeferSignals {
    static inline volatile std::sig_atomic_t pending = 0;
    struct sigaction oldInt{}, oldTerm{};
    DeferSignals() {
        pending = 0;
        struct sigaction hold{}; hold.sa_handler = [](int sig) { pending = sig; }; sigemptyset(&hold.sa_mask);
        sigaction(SIGINT, &hold, &oldInt); sigaction(SIGTERM, &hold, &oldTerm);
    }
    ~DeferSignals() {
        sigaction(SIGINT, &oldInt, nullptr); sigaction(SIGTERM, &oldTerm, nullptr);
        if (pending) std::raise(pending);
    }
};

// Order of one file's matches in every result: by offset, then keyword.
inline void sortMatches(std::vector<Match>& matches) {
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        return a.byteOffset != b.byteOffset ? a.byteOffset < b.byteOffset : a.keyword < b.keyword;
    });
}
class SearchSession {
    struct Entry { uint64_t hash; std::vector<Match> matches; FileStat stat{}; };
    std::map<std::string, Entry> entries;
    std::vector<std::string> keywords;
    bool ignoreCase = false, wholeWord = false;
    std::string signature;
    // Sizes, not capacities, so the estimate is the same after a load.
    static size_t matchBytes(const Match& m) { return sizeof(Match) + m.file.size() + m.keyword.size() + m.context.size() + m.text.size(); }
    static size_t entryBytes(const std::pair<const std::string, Entry>& entry) {
        size_t bytes = sizeof(entry) + entry.first.size();
        for (const auto& m : entry.second.matches) bytes += matchBytes(m);
        return bytes;
    }
    void loadSnapshot(const std::string& path, const std::string& expected, size_t budget) {
        if (path.empty()) return;
        std::error_code error; const auto bytes = std::filesystem::file_size(path, error);
        if (error || bytes > std::min<size_t>(budget * 2, 128 * 1024 * 1024)) return;
        std::ifstream input(path, std::ios::binary);
        std::string magic, identity;
        size_t count = 0;
        if (!(input >> magic >> std::quoted(identity) >> count) || magic != "SCOUT4" || identity != expected || count > 1000000) return;
        std::map<std::string, Entry> loaded; size_t total = 0;
        for (size_t i = 0; i < count; ++i) {
            std::string file; Entry entry{}; size_t matches = 0;
            FileStat& st = entry.stat;
            if (!(input >> std::quoted(file) >> entry.hash >> st.device >> st.inode >> st.size >> st.mtimeSec >> st.mtimeNsec >> st.ctimeSec >> st.ctimeNsec >> matches) || file.size() > 1048576 || matches > 1000000) return;
            for (size_t j = 0; j < matches; ++j) {
                Match m; m.file = file;
                if (!(input >> m.byteOffset >> m.line >> m.column >> std::quoted(m.keyword) >> std::quoted(m.context) >> std::quoted(m.text) >> m.startLine >> m.startCharacter >> m.endLine >> m.endCharacter >> m.validUtf8)) return;
                if (std::find(keywords.begin(), keywords.end(), m.keyword) == keywords.end()) return;
                if (m.endLine < m.startLine || (m.endLine == m.startLine && m.endCharacter < m.startCharacter)) return;
                if (!m.line || !m.column || m.keyword.empty() || m.keyword.size() > 1048576 || m.context.size() > 1048576 || m.text.empty() || m.text.size() > 1048576 || m.byteOffset > std::numeric_limits<size_t>::max() - m.text.size()) return;
                if (m.text.size() != m.keyword.size()) m.length = m.text.size();
                total += matchBytes(m);
                if (total > budget) return;
                entry.matches.push_back(std::move(m));
            }
            auto inserted = loaded.emplace(file, std::move(entry));
            if (!inserted.second) return;
            total += sizeof(*inserted.first) + file.size(); if (total > budget) return;
        }
        input >> std::ws; if (!input.eof()) return;
        for (auto& entry : loaded) sortMatches(entry.second.matches);
        entries = std::move(loaded);
    }
    void saveSnapshot(const std::string& path, const std::vector<std::string>& protectedFiles) const {
        if (path.empty()) return;
        auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        std::ostringstream out;
        out << "SCOUT4\n" << std::quoted(signature) << '\n' << entries.size() << '\n';
        for (const auto& entry : entries) {
            const FileStat& st = entry.second.stat;
            out << std::quoted(entry.first) << ' ' << entry.second.hash << ' ' << st.device << ' ' << st.inode << ' ' << st.size << ' '
                << st.mtimeSec << ' ' << st.mtimeNsec << ' ' << st.ctimeSec << ' ' << st.ctimeNsec << ' ' << entry.second.matches.size() << '\n';
            for (const auto& m : entry.second.matches) out << m.byteOffset << ' ' << m.line << ' ' << m.column << ' ' << std::quoted(m.keyword) << ' ' << std::quoted(m.context) << ' ' << std::quoted(m.text) << ' ' << m.startLine << ' ' << m.startCharacter << ' ' << m.endLine << ' ' << m.endCharacter << ' ' << m.validUtf8 << '\n';
        }
        const std::string data = out.str();
        DeferSignals defer;
        std::string pattern = path + ".tmp.XXXXXX";
        std::vector<char> name(pattern.begin(), pattern.end()); name.push_back(0);
        int fd = mkstemp(name.data());
        try {
            if (fd < 0) throw std::runtime_error("Cannot create cache temporary file");
            // Write through the descriptor mkstemp opened; never reopen the path.
            for (size_t written = 0; written < data.size();) {
                const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
                if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("Cannot save cache snapshot"); }
                written += static_cast<size_t>(n);
            }
            if (::close(fd) != 0) { fd = -1; throw std::runtime_error("Cannot save cache snapshot"); }
            fd = -1;
            // Re-check just before replacing: the destination may have changed since the scan started.
            cachesafety::validateDestination(path, protectedFiles);
            std::filesystem::rename(name.data(), path);
        } catch (...) {
            if (fd >= 0) ::close(fd);
            std::error_code ignored; std::filesystem::remove(name.data(), ignored);
            throw;
        }
    }
    std::vector<std::string> onlyPaths, lastExtensions;
    bool useOnly = false, complete = false;
    std::unique_ptr<AhoCorasick> matcher;
    Teddy teddy;
    static constexpr size_t kPrefilterKeywords = 16;
    bool teddyReady = false;
    mutable std::atomic<size_t> prefilterScans{0};
    // Every (start, id) occurrence in data[0, size), from the prefilter when the keyword set has
    // one, otherwise from the automaton. Order differs between the two; callers sort by start.
    template <class Emit>
    void scanText(const AhoCorasick& ac, const char* data, size_t size, Emit&& emit) const {
        if (!teddyReady || &ac != matcher.get()) { ac.scan(data, size, emit); return; }
        prefilterScans.fetch_add(1, std::memory_order_relaxed);
        const size_t from = teddy.scan(data, size, emit);
        if (from < size) ac.scan(data + from, size - from, [&](size_t start, uint32_t id) { return emit(from + start, id); });
    }
    std::vector<std::string> matcherWords;
    bool matcherIgnoreCase = false;
    tok::Kind matcherKind = tok::Kind::Bytes;
    // True when the matcher runs on a normalized copy of each file rather than the raw bytes.
    static bool normalizes(tok::Kind kind, bool ignoreCase) {
        return kind == tok::Kind::Ident || (kind == tok::Kind::Unicode && ignoreCase);
    }
    // The compiled automaton is reused across watch rounds until the keywords, case option or tokenizer change.
    // Pattern ids always index `words`; normalized patterns are added in the same order.
    const AhoCorasick& matcherFor(const std::vector<std::string>& words, bool caseInsensitive, tok::Kind kind) {
        if (!matcher || matcherWords != words || matcherIgnoreCase != caseInsensitive || matcherKind != kind) {
            const bool normalized = normalizes(kind, caseInsensitive);
            auto fresh = std::make_unique<AhoCorasick>(kind == tok::Kind::Bytes && caseInsensitive);
            for (const auto& word : words) fresh->addKeyword(normalized ? tok::normalizeKeyword(kind, word) : word);
            fresh->build();
            // Sets of up to 16 keywords, none shorter than 3 bytes, also get the SIMD prefilter. Shorter
            // keywords, and 25 or more common ones, flag too many offsets for it to beat the automaton
            // (bench/matchers).
            // SCOUT_MATCHER=dfa turns it off for benchmarks and differential tests.
            const char* choice = std::getenv("SCOUT_MATCHER");
            const auto& keywords = fresh->getKeywords();
            const bool selective = keywords.size() <= kPrefilterKeywords && std::all_of(keywords.begin(), keywords.end(), [](const std::string& k) { return k.size() >= 3; });
            teddyReady = selective && !(choice && std::string(choice) == "dfa") && teddy.build(keywords, kind == tok::Kind::Bytes && caseInsensitive);
            matcher = std::move(fresh); matcherWords = words; matcherIgnoreCase = caseInsensitive; matcherKind = kind; ++matcherBuilds;
        }
        return *matcher;
    }
    // Number of slices for a buffer: 1 up to --slice-kb, otherwise enough slices of at most that
    // size, rounded up to a multiple of the thread count so the last round is not half idle.
    static size_t sliceCount(size_t size, size_t sliceBytes, size_t threads) {
        if (size <= sliceBytes) return 1;
        size_t count = (size + sliceBytes - 1) / sliceBytes;
        threads = std::max<size_t>(1, threads);
        return (count + threads - 1) / threads * threads;
    }
public:
    // Accepted matches of one file before they become Match objects: original byte span and
    // keyword index. `bounds` are the slice limits (positions the range walk visits) and
    // `hits[i]` holds the matches starting in slice i, sorted by (start, id).
    struct Hit { size_t start, end; uint32_t id; };
    struct FileHits { std::vector<size_t> bounds; std::vector<std::vector<Hit>> hits; size_t total = 0; };
    FileHits findHits(const std::string& text, const AhoCorasick& ac, tok::Kind kind,
                      const Options& options, tok::Normalized& normalized, size_t threads) const {
        const auto& patterns = ac.getKeywords();  // as scanned (normalized when the tokenizer normalizes)
        size_t maxLen = 0; for (const auto& p : patterns) maxLen = std::max(maxLen, p.size());
        const size_t slices = sliceCount(text.size(), options.sliceBytes, threads);
        // Slice bounds are positions the range walk visits (character starts, never inside \r\n),
        // so normalizing or walking a slice on its own gives exactly the whole-file result.
        std::vector<size_t> bounds(slices + 1, text.size());
        bounds[0] = 0;
        for (size_t i = 1; i < slices; ++i) bounds[i] = std::max(bounds[i - 1], rangeSync(text, text.size() / slices * i));
        std::vector<std::vector<Hit>> hits(slices);  // per slice, by original start
        const auto byStart = [](const Hit& a, const Hit& b) { return a.start != b.start ? a.start < b.start : a.id < b.id; };
        // -l needs one hit: scan slices in order, a batch of `threads` at a time, and stop after a batch with a hit.
        const auto eachSlice = [&](auto&& scanSlice) {
            if (!detail.firstOnly) { parallelFor(slices, threads, scanSlice); return; }
            const size_t batch = std::max<size_t>(1, threads);
            for (size_t first = 0; first < slices; first += batch) {
                const size_t count = std::min(batch, slices - first);
                parallelFor(count, threads, [&](size_t k) { scanSlice(first + k); });
                for (size_t i = first; i < first + count; ++i) if (!hits[i].empty()) return;
            }
        };
        if (!patterns.empty()) {
            if (normalizes(kind, options.ignoreCase)) {
                std::vector<tok::Normalized> storage;
                tok::Normalized* parts = &normalized;
                if (slices == 1) tok::normalize(kind, text, normalized);
                else {
                    storage.resize(slices); parts = storage.data();
                    // Normalize into a thread-local object and move it in: the parts' headers share cache
                    // lines, and writing them on every byte from several threads is false sharing.
                    parallelFor(slices, threads, [&](size_t i) {
                        tok::Normalized local; tok::normalize(kind, text, local, bounds[i], bounds[i + 1]); storage[i] = std::move(local);
                    });
                }
                std::vector<size_t> partStart(slices + 1, 0);
                for (size_t i = 0; i < slices; ++i) partStart[i + 1] = partStart[i] + parts[i].text.size();
                // Normalized position (whole file) -> its part and the offset inside it.
                const auto locate = [&](size_t g) {
                    const size_t p = size_t(std::upper_bound(partStart.begin(), partStart.begin() + slices, g) - partStart.begin()) - 1;
                    return std::make_pair(p, g - partStart[p]);
                };
                eachSlice([&](size_t i) {
                    const auto& part = parts[i];
                    std::vector<Hit> found;  // local for the same false-sharing reason
                    const auto accept = [&](size_t g, uint32_t id) {
                        const auto first = locate(g), last = locate(g + patterns[id].size() - 1);
                        const size_t s = parts[first.first].from(first.second), e = parts[last.first].to(last.second);
                        if (tok::acceptSpan(kind, text, s, e, options.wholeWord, options.subword)) found.push_back({s, e, id});
                    };
                    scanText(ac, part.text.data(), part.text.size(), [&](size_t k, uint32_t id) {
                        accept(partStart[i] + k, id); return !(detail.firstOnly && !found.empty());
                    });
                    // Seam: matches that start near the end of this part and continue into later parts.
                    if (i + 1 < slices && maxLen > 1 && !part.text.empty() && !(detail.firstOnly && !found.empty())) {
                        const size_t tail = std::min(maxLen - 1, part.text.size()), want = tail + maxLen - 1;
                        std::string seam = part.text.substr(part.text.size() - tail);
                        for (size_t q = i + 1; q < slices && seam.size() < want; ++q) seam.append(parts[q].text, 0, want - seam.size());
                        const size_t base = partStart[i + 1] - tail;
                        scanText(ac, seam.data(), seam.size(), [&](size_t k, uint32_t id) {
                            if (k < tail && k + patterns[id].size() > tail) accept(base + k, id);
                            return !(detail.firstOnly && !found.empty());
                        });
                    }
                    std::sort(found.begin(), found.end(), byStart);
                    hits[i] = std::move(found);
                });
            } else {
                eachSlice([&](size_t i) {
                    const size_t s = bounds[i], e = bounds[i + 1];
                    if (s == e) return;
                    // Scan past the slice end far enough to finish any match that starts inside it.
                    const size_t stop = std::min(text.size(), e + maxLen - 1);
                    std::vector<Hit> found;
                    scanText(ac, text.data() + s, stop - s, [&](size_t k, uint32_t id) {
                        const size_t start = s + k, end = start + patterns[id].size();
                        if (start < e && tok::acceptSpan(kind, text, start, end, options.wholeWord, options.subword)) found.push_back({start, end, id});
                        return !(detail.firstOnly && !found.empty());
                    });
                    std::sort(found.begin(), found.end(), byStart);
                    hits[i] = std::move(found);
                });
            }
        }
        size_t total = 0; for (const auto& h : hits) total += h.size();
        return FileHits{std::move(bounds), std::move(hits), total};
    }
    // Line, line start and range-walk state at each slice start: a parallel summary of every slice,
    // then a serial prefix over the summaries.
    struct SliceStart { size_t line = 1, lineStart = 0; RangeWalker walker; };
    static std::vector<SliceStart> sliceStarts(const std::string& text, const std::vector<size_t>& bounds, size_t threads, bool ranges) {
        const size_t slices = bounds.size() - 1;
        std::vector<SliceStart> starts(slices);
        if (slices < 2) return starts;
        struct Summary { size_t newlines = 0, lastNewline = std::string::npos; RangeWalker walk; };
        std::vector<Summary> sums(slices);
        parallelFor(slices - 1, threads, [&](size_t i) {
            Summary sum;
            for (size_t pos = bounds[i]; pos < bounds[i + 1];) {
                const void* nl = std::memchr(text.data() + pos, '\n', bounds[i + 1] - pos);
                if (!nl) break;
                pos = static_cast<const char*>(nl) - text.data(); sum.lastNewline = pos; ++sum.newlines; ++pos;
            }
            if (ranges) { sum.walk.pos = bounds[i]; sum.walk.advanceTo(text, bounds[i + 1]); }
            sums[i] = sum;
        });
        for (size_t i = 1; i < slices; ++i) {
            const auto& prev = starts[i - 1]; const auto& sum = sums[i - 1]; auto& cur = starts[i];
            cur.line = prev.line + sum.newlines;
            cur.lineStart = sum.lastNewline == std::string::npos ? prev.lineStart : sum.lastNewline + 1;
            cur.walker.pos = bounds[i];
            cur.walker.line = prev.walker.line + sum.walk.line;
            cur.walker.character = sum.walk.line ? sum.walk.character : prev.walker.character + sum.walk.character;
            cur.walker.valid = prev.walker.valid && sum.walk.valid;
        }
        return starts;
    }
private:
    // Matches one file. Above --slice-kb the work is split into slices on `threads` threads:
    // normalization, scanning, line counting and UTF-16 ranges all run per slice, and the
    // result is identical to a single-slice run (docs/changes/SC-33.md).
    std::vector<Match> matchBuffer(const std::string& file, const std::string& text, const AhoCorasick& ac, tok::Kind kind,
                                   const Options& options, tok::Normalized& normalized, size_t threads) const {
        auto found = findHits(text, ac, kind, options, normalized, threads);
        const auto& bounds = found.bounds; const auto& hits = found.hits; const size_t total = found.total;
        const size_t slices = hits.size();
        if (!total) return {};
        if (!detail.locations) {
            std::vector<Match> matches; matches.reserve(total);
            for (const auto& part : hits) for (const auto& hit : part) {
                Match m; m.file = file; m.byteOffset = hit.start; m.keyword = matcherWords[hit.id];
                if (hit.end - hit.start != m.keyword.size()) m.length = hit.end - hit.start;
                matches.push_back(std::move(m));
            }
            return matches;
        }
        const auto starts = sliceStarts(text, bounds, threads, detail.ranges);
        std::vector<std::vector<Match>> built(slices);
        parallelFor(slices, threads, [&](size_t i) {
            std::vector<Match> matches; matches.reserve(hits[i].size());
            size_t line = starts[i].line, lineStart = starts[i].lineStart, cursor = bounds[i];
            for (const auto& hit : hits[i]) {
                // Advance the line counter to the match start; hits are sorted, so this is one pass.
                while (cursor < hit.start) {
                    const void* nl = std::memchr(text.data() + cursor, '\n', hit.start - cursor);
                    if (!nl) { cursor = hit.start; break; }
                    cursor = static_cast<const char*>(nl) - text.data() + 1; ++line; lineStart = cursor;
                }
                const auto& word = matcherWords[hit.id];
                const size_t length = hit.end - hit.start;
                Match m{file, hit.start, word, extractContext(text, hit.start, length, 30)};
                m.line = line; m.column = hit.start - lineStart + 1;
                m.text = text.substr(hit.start, length);
                if (length != word.size()) m.length = length;
                matches.push_back(std::move(m));
            }
            if (detail.ranges) annotateRanges(matches, text, starts[i].walker);
            built[i] = std::move(matches);
        });
        if (slices == 1) return std::move(built[0]);
        std::vector<Match> matches; matches.reserve(total);
        for (auto& part : built) std::move(part.begin(), part.end(), std::back_inserter(matches));
        return matches;
    }
public:
    // What each match needs. The defaults keep everything, which watch, browse and --cache rely on.
    struct Detail {
        bool retain = true;      // fingerprint files and keep results for the next round or the cache
        bool locations = true;   // line, column, context and matched text
        bool ranges = true;      // UTF-16 editor ranges (json, jsonl, lsp)
        bool firstOnly = false;  // one match per file is enough (--files-with-matches)

        bool reduced() const { return !locations || !ranges || firstOnly; }

        static Detail forOptions(const Options& options) {
            Detail detail;
            if (options.watch || options.browse || !options.cache.empty()) return detail;
            const bool summary = options.countOnly || options.filesOnly;
            const bool editorRanges = options.format == "json" || options.format == "jsonl" || options.format == "lsp";
            detail.retain = false;
            detail.locations = !summary;
            detail.ranges = !summary && editorRanges;
            detail.firstOnly = options.filesOnly && options.requireAll.empty() && options.requireAny.empty() && !options.stats;
            return detail;
        }
    } detail;
    // Optional consumer of raw per-file hits. When set, scan() builds no Match objects and
    // returns nothing: each file index is reported at most once, from worker threads, in any order.
    // file and skip only queue output; workers call drain, holding no lock, to write it. Workers call
    // waitForRoom before taking a file. After a failure no later file is taken, abort is called, and
    // scan() throws.
    struct Stream {
        virtual ~Stream() = default;
        virtual void begin(const std::vector<std::string>& files) = 0;
        virtual void file(size_t index, const std::string& text, FileHits&& hits, size_t threads) = 0;
        virtual void skip(size_t index) = 0;
        virtual void waitForRoom() = 0;
        virtual void abort() = 0;
        virtual void drain() = 0;
    };
    Stream* stream = nullptr;
    // Limits the next scan to these files (spelled as collectFiles spells them), or not, when the
    // previous round left a complete index for the same query. Set before every watch round, so a
    // request never outlives a round that failed before scanning. Files that no longer
    // exist, or are no longer regular files, are dropped from the index. Ignore rules are not
    // re-checked: the caller (the watcher) only reports paths a search would visit.
    void limitNextScanTo(std::optional<std::vector<std::string>> paths) { useOnly = paths.has_value(); onlyPaths = paths ? std::move(*paths) : std::vector<std::string>{}; }
    static bool spelledAsListed(const std::string& path, std::map<std::string, std::set<std::string>>& names) {
        const std::filesystem::path file(path);
        const std::string directory = file.has_parent_path() ? file.parent_path().string() : ".";
        auto found = names.find(directory);
        if (found == names.end()) {
            found = names.emplace(directory, std::set<std::string>{}).first;
            if (DIR* dir = ::opendir(directory.c_str())) {
                while (const dirent* entry = ::readdir(dir)) found->second.insert(entry->d_name);
                ::closedir(dir);
            }
        }
        return found->second.count(file.filename().string()) > 0;
    }
    size_t incrementalRounds = 0;
    size_t listedFiles = 0;  // files this round considered: the whole tree, or only the changed ones
    size_t matcherBuilds = 0;
    // Whether the last scan matched any buffer with the prefilter.
    bool prefilterActive() const { return prefilterScans > 0; }
    std::vector<std::string> oversizedFiles;  // skipped this round for --max-file-mb, sorted
    size_t readFiles = 0, readBytes = 0, scannedFiles = 0, cacheHits = 0, scannedBytes = 0, retainedBytes = 0, evictedFiles = 0;
    std::vector<Match> scan(const Options& options, const std::vector<std::string>& words) try {
        if (detail.retain && detail.reduced()) throw std::logic_error("SearchSession: reduced match detail cannot be retained");
        prefilterScans = 0;
        readFiles = readBytes = scannedFiles = cacheHits = scannedBytes = 0;
        const bool wantOnly = useOnly; useOnly = false;
        const bool wasComplete = complete; complete = false;  // stays false if this round throws
        const std::vector<std::string> previousOversized = std::move(oversizedFiles);
        oversizedFiles.clear();
        cachesafety::validateDestination(options.cache, {options.keywords, options.config});
        std::ostringstream identity;
        identity << std::quoted(std::filesystem::absolute(options.root).lexically_normal().string()) << ' ' << options.ignoreCase << options.wholeWord << ' ' << options.tokenizer << options.subword;
        for (const auto& word : words) identity << ' ' << std::quoted(word);
        const bool changedQuery = signature != identity.str();
        if (changedQuery) {
            entries.clear(); keywords = words; ignoreCase = options.ignoreCase; wholeWord = options.wholeWord;
            signature = identity.str(); loadSnapshot(options.cache, signature, options.indexBytes);
        }
        const size_t previousEntries = entries.size();
        evictedFiles = 0;
        const tok::Kind kind = tok::parse(options.tokenizer);
        const AhoCorasick& ac = matcherFor(words, options.ignoreCase, kind);
        bool incremental = wantOnly && wasComplete && !changedQuery && detail.retain && !options.verifyContent &&
                           options.extensions == lastExtensions;
        lastExtensions = options.extensions;
        std::vector<std::string> files;
        std::set<std::string> requested;
        if (incremental) {
            requested.insert(onlyPaths.begin(), onlyPaths.end());
            std::map<std::string, std::set<std::string>> names;  // directory -> entries, read once per round
            for (const auto& path : requested) {
                struct stat st{};
                if (::lstat(path.c_str(), &st) != 0) {
                    if (errno == ENOENT || errno == ENOTDIR) continue;  // gone
                    incremental = false; break;  // a full round reports the error
                }
                if (!S_ISREG(st.st_mode)) continue;
                // Events name only the path written through; other hard links to the inode
                // changed too, and only a full round finds them. On a case- or normalization-
                // insensitive filesystem a renamed file's old spelling still resolves, so a path
                // that is not spelled as its directory entry also needs a full round.
                if (st.st_nlink > 1 || !spelledAsListed(path, names)) { incremental = false; break; }
                files.push_back(path);
            }
        }
        if (incremental) {
            ++incrementalRounds;
        } else {
            files.clear(); requested.clear();
            IgnoreRules ignore; ignore.loadFromFile((std::filesystem::path(options.root) / ".scoutignore").string());
            files = collectFiles(options.root, ignore);
        }
        onlyPaths.clear();
        listedFiles = incremental ? requested.size() : files.size();
        // Scout's own files are never search input, however they are spelled (symlink, hard link, ../).
        std::vector<cachesafety::FileId> ownFiles;
        for (const auto& own : {options.keywords, options.cache, options.config}) {
            cachesafety::FileId id{}; if (!own.empty() && cachesafety::fileId(own, id)) ownFiles.push_back(id);
        }
        files.erase(std::remove_if(files.begin(), files.end(), [&](const std::string& path) {
            cachesafety::FileId id{};
            if (!ownFiles.empty() && cachesafety::fileId(path, id))
                for (const auto& own : ownFiles) if (own.device == id.device && own.inode == id.inode) return true;
            return !options.extensions.empty() && std::find(options.extensions.begin(), options.extensions.end(), std::filesystem::path(path).extension().string()) == options.extensions.end();
        }), files.end());
        if (incremental) {
            // Only the listed files can have changed; filtered-out ones (Scout's own files, other
            // extensions) are dropped like vanished ones.
            const std::set<std::string> kept(files.begin(), files.end());
            for (const auto& path : requested) if (!kept.count(path)) entries.erase(path);
        } else {
            const std::set<std::string> live(files.begin(), files.end());
            for (auto it = entries.begin(); it != entries.end();) { if (!live.count(it->first)) it = entries.erase(it); else ++it; }
        }
        std::vector<Match> results;
        // One bounded pool of workers pulls files in order. Each worker reads a file once and
        // derives the fingerprint, matches and coordinates from that single buffer.
        struct Slot { bool hit = false, scanned = false, read = false, oversized = false; size_t bytes = 0; FileStat stat{}, trusted{}; Entry entry; };
        std::vector<Slot> slots(files.size());
        std::atomic<size_t> next{0};
        std::atomic<bool> failed{false};
        std::exception_ptr failure; std::mutex failureMutex;
        // Reads, fingerprints and (if changed) matches file i, using `threads` for one large file.
        auto process = [&](size_t i, std::string& buffer, tok::Normalized& normalized, size_t threads) {
            const auto& file = files[i];
            auto cached = detail.retain ? entries.find(file) : entries.end();
            const auto readStart = std::chrono::system_clock::now();
            slots[i].stat = readSnapshot(file, buffer, threads);
            slots[i].trusted = trustedStat(slots[i].stat, readStart);
            slots[i].read = true;
            const uint64_t hash = detail.retain ? fingerprintBytes(buffer.data(), buffer.size(), threads) : 0;
            if (cached != entries.end() && cached->second.hash == hash) { slots[i].hit = true; return; }
            slots[i].scanned = true; slots[i].bytes = buffer.size();
            if (stream) { stream->file(i, buffer, findHits(buffer, ac, kind, options, normalized, threads), threads); return; }
            slots[i].entry = Entry{hash, matchBuffer(file, buffer, ac, kind, options, normalized, threads), slots[i].trusted};
        };
        if (stream && detail.retain) throw std::logic_error("A streamed search cannot retain results");
        if (stream) stream->begin(files);
        std::vector<size_t> large;  // files above --slice-kb, split across all threads after the pool
        std::mutex largeMutex;
        std::string largeBuffer; tok::Normalized largeNormalized;
        auto work = [&] {
            std::string buffer; tok::Normalized normalized;
            for (;;) {
                if (stream) stream->waitForRoom();
                size_t i;
                if (failed || (i = next.fetch_add(1)) >= files.size()) break;
                try {
                    const auto& file = files[i];
                    auto cached = detail.retain ? entries.find(file) : entries.end();
                    // Stat pre-check: an unchanged file version is not read at all (unless --verify-content).
                    const FileStat current = statFile(file);
                    // Oversized files are never read: memory per worker stays bounded by --max-file-mb.
                    if (current.size > options.maxFileBytes) { slots[i].oversized = true; if (stream) { stream->skip(i); stream->drain(); } continue; }
                    if (cached != entries.end() && !options.verifyContent && cached->second.stat.valid() &&
                        cached->second.stat == current) { slots[i].hit = true; continue; }
                    if (options.threads > 1 && current.size > options.sliceBytes) {
                        {
                            std::lock_guard<std::mutex> lock(largeMutex);
                            // Streamed output is written in path order, so a large file is matched where it
                            // stands instead of after the pool, one at a time, on every thread.
                            if (!stream) { large.push_back(i); continue; }
                            process(i, largeBuffer, largeNormalized, options.threads);
                        }
                        stream->drain();
                        continue;
                    }
                    process(i, buffer, normalized, 1);
                    if (stream) stream->drain();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(failureMutex);
                    if (!failure) failure = std::current_exception();
                    failed = true;
                    if (stream) stream->abort();
                }
            }
        };
        const size_t workers = std::max<size_t>(1, std::min(options.threads, files.size()));
        std::vector<std::thread> pool;
        try { for (size_t t = 1; t < workers; ++t) pool.emplace_back(work); }
        catch (...) { failed = true; if (stream) stream->abort(); for (auto& thread : pool) thread.join(); throw; }
        work();
        for (auto& thread : pool) thread.join();
        if (failure) std::rethrow_exception(failure);
        // One large file at a time, each on every thread: memory stays at one large file.
        std::sort(large.begin(), large.end());
        if (!large.empty()) {
            std::string buffer; tok::Normalized normalized;
            for (size_t i : large) process(i, buffer, normalized, options.threads);
        }
        std::set<std::string> rebuilt;
        for (size_t i = 0; i < files.size(); ++i) {
            if (slots[i].oversized) { oversizedFiles.push_back(files[i]); entries.erase(files[i]); continue; }
            if (slots[i].read) { ++readFiles; readBytes += slots[i].stat.size; }
            if (slots[i].hit) { ++cacheHits; if (slots[i].read) entries[files[i]].stat = slots[i].trusted; continue; }
            ++scannedFiles; scannedBytes += slots[i].bytes;
            if (stream) continue;
            if (entries.count(files[i])) rebuilt.insert(files[i]);  // changed content, not a rescan after eviction
            sortMatches(slots[i].entry.matches);
            entries[files[i]] = std::move(slots[i].entry);
        }
        if (detail.retain) for (const auto& entry : entries) results.insert(results.end(), entry.second.matches.begin(), entry.second.matches.end());
        else {  // nothing is kept for a later round: move the results out instead of copying them
            for (auto& entry : entries) std::move(entry.second.matches.begin(), entry.second.matches.end(), std::back_inserter(results));
            entries.clear();
        }
        // Entries iterate in path order and each keeps its matches sorted, so the concatenation is
        // already ordered by (file, offset, keyword); no global sort is needed (SC-42).
        retainedBytes = 0;
        for (const auto& entry : entries) retainedBytes += entryBytes(entry);
        // Entries over the whole budget go first, then those whose content did not change.
        for (auto it = entries.begin(); retainedBytes > options.indexBytes && it != entries.end();) {
            const size_t bytes = entryBytes(*it);
            if (bytes <= options.indexBytes) { ++it; continue; }
            retainedBytes -= bytes; it = entries.erase(it); ++evictedFiles;
        }
        for (bool fresh : {false, true})
            for (auto it = entries.begin(); retainedBytes > options.indexBytes && it != entries.end();) {
                if (rebuilt.count(it->first) != fresh) { ++it; continue; }
                retainedBytes -= entryBytes(*it); it = entries.erase(it); ++evictedFiles;
            }
        if (incremental) {  // files not looked at this round keep their earlier --max-file-mb status
            const std::set<std::string> now(oversizedFiles.begin(), oversizedFiles.end());
            for (const auto& file : previousOversized) if (!requested.count(file) && !now.count(file)) oversizedFiles.push_back(file);
            std::sort(oversizedFiles.begin(), oversizedFiles.end());
        }
        if (changedQuery || scannedFiles || previousEntries != entries.size()) saveSnapshot(options.cache, {options.keywords, options.config});
        // The index now describes every file a full walk would find, unless results were evicted.
        complete = detail.retain && evictedFiles == 0;
        return results;
    } catch (const std::filesystem::filesystem_error& error) {
        if (error.code() == std::errc::no_such_file_or_directory) throw RetryScan(error.what());
        throw;
    }
};

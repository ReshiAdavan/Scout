#pragma once
#include "match.h"
#include "ahoCorasick.h"
#include "../helpers/scanError.h"
#include "../helpers/ignoreRules.h"
#include <filesystem>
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
#include <mutex>
#include <thread>
#include "../helpers/fileSnapshot.h"
#include "../helpers/tokenizers.h"
#include <cerrno>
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
class SearchSession {
    struct Entry { uint64_t hash; std::vector<Match> matches; FileStat stat{}; };
    std::map<std::string, Entry> entries;
    std::vector<std::string> keywords;
    bool ignoreCase = false, wholeWord = false;
    std::string signature;
    static size_t entryBytes(const std::pair<const std::string, Entry>& entry) {
        size_t bytes = sizeof(entry) + entry.first.capacity();
        for (const auto& m : entry.second.matches) bytes += sizeof(Match) + m.file.capacity() + m.keyword.capacity() + m.context.capacity() + m.text.capacity();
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
                total += sizeof(Match) + m.file.capacity() + m.keyword.capacity() + m.context.capacity() + m.text.capacity();
                if (total > budget) return;
                entry.matches.push_back(std::move(m));
            }
            auto inserted = loaded.emplace(file, std::move(entry));
            if (!inserted.second) return;
            total += sizeof(*inserted.first) + file.capacity(); if (total > budget) return;
        }
        input >> std::ws; if (!input.eof()) return;
        entries = std::move(loaded);
    }
    void saveSnapshot(const std::string& path, const std::vector<std::string>& protectedFiles) const {
        if (path.empty()) return;
        auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        std::string pattern = path + ".tmp.XXXXXX";
        std::vector<char> name(pattern.begin(), pattern.end()); name.push_back(0);
        int fd = mkstemp(name.data()); if (fd < 0) throw std::runtime_error("Cannot create cache temporary file");
        try {
            std::ostringstream out;
            out << "SCOUT4\n" << std::quoted(signature) << '\n' << entries.size() << '\n';
            for (const auto& entry : entries) {
                const FileStat& st = entry.second.stat;
                out << std::quoted(entry.first) << ' ' << entry.second.hash << ' ' << st.device << ' ' << st.inode << ' ' << st.size << ' '
                    << st.mtimeSec << ' ' << st.mtimeNsec << ' ' << st.ctimeSec << ' ' << st.ctimeNsec << ' ' << entry.second.matches.size() << '\n';
                for (const auto& m : entry.second.matches) out << m.byteOffset << ' ' << m.line << ' ' << m.column << ' ' << std::quoted(m.keyword) << ' ' << std::quoted(m.context) << ' ' << std::quoted(m.text) << ' ' << m.startLine << ' ' << m.startCharacter << ' ' << m.endLine << ' ' << m.endCharacter << ' ' << m.validUtf8 << '\n';
            }
            // Write through the descriptor mkstemp opened; never reopen the path.
            const std::string data = out.str();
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
        } catch (...) { if (fd >= 0) ::close(fd); std::filesystem::remove(name.data()); throw; }
    }
    std::unique_ptr<AhoCorasick> matcher;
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
            matcher = std::move(fresh); matcherWords = words; matcherIgnoreCase = caseInsensitive; matcherKind = kind; ++matcherBuilds;
        }
        return *matcher;
    }
    std::vector<Match> matchBuffer(const std::string& file, const std::string& text, const AhoCorasick& ac, tok::Kind kind,
                                   const Options& options, tok::Normalized& normalized) const {
        const auto& patterns = ac.getKeywords();  // as scanned (normalized when the tokenizer normalizes)
        struct Hit { size_t start, end; uint32_t id; };
        std::vector<Hit> hits;
        if (!patterns.empty()) {
            if (normalizes(kind, options.ignoreCase)) {
                tok::normalize(kind, text, normalized);
                ac.scan(normalized.text.data(), normalized.text.size(), [&](size_t start, uint32_t id) {
                    const size_t s = normalized.from(start), e = normalized.to(start + patterns[id].size() - 1);
                    if (tok::acceptSpan(kind, text, s, e, options.wholeWord, options.subword)) hits.push_back({s, e, id});
                });
            } else {
                ac.scan(text.data(), text.size(), [&](size_t start, uint32_t id) {
                    const size_t end = start + patterns[id].size();
                    if (tok::acceptSpan(kind, text, start, end, options.wholeWord, options.subword)) hits.push_back({start, end, id});
                });
            }
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.start != b.start ? a.start < b.start : a.id < b.id; });
        std::vector<Match> matches; matches.reserve(hits.size());
        size_t line = 1, lineStart = 0, cursor = 0;
        for (const auto& hit : hits) {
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
        annotateRanges(matches, text);
        return matches;
    }
public:
    size_t matcherBuilds = 0;
    std::vector<std::string> oversizedFiles;  // skipped this round for --max-file-mb, sorted
    size_t readFiles = 0, readBytes = 0, scannedFiles = 0, cacheHits = 0, scannedBytes = 0, retainedBytes = 0, evictedFiles = 0;
    std::vector<Match> scan(const Options& options, const std::vector<std::string>& words) try {
        readFiles = readBytes = scannedFiles = cacheHits = scannedBytes = 0;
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
        IgnoreRules ignore; ignore.loadFromFile((std::filesystem::path(options.root) / ".scoutignore").string());
        auto files = collectFiles(options.root, ignore);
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
        const std::set<std::string> live(files.begin(), files.end());
        for (auto it = entries.begin(); it != entries.end();) { if (!live.count(it->first)) it = entries.erase(it); else ++it; }
        std::vector<Match> results;
        // One bounded pool of workers pulls files in order. Each worker reads a file once and
        // derives the fingerprint, matches and coordinates from that single buffer.
<<<<<<< HEAD
        struct Slot { bool hit = false, scanned = false, read = false; size_t bytes = 0; FileStat stat{}, trusted{}; Entry entry; };
=======
        struct Slot { bool hit = false, scanned = false, read = false, oversized = false; size_t bytes = 0; FileStat stat{}; Entry entry; };
>>>>>>> cdb85fa (SC-32: Bound per-file memory for tokenized scans)
        std::vector<Slot> slots(files.size());
        std::atomic<size_t> next{0};
        std::atomic<bool> failed{false};
        std::exception_ptr failure; std::mutex failureMutex;
        auto work = [&] {
            std::string buffer; tok::Normalized normalized;
            for (size_t i; !failed && (i = next.fetch_add(1)) < files.size();) {
                try {
                    const auto& file = files[i];
                    auto cached = entries.find(file);
                    // Stat pre-check: an unchanged file version is not read at all (unless --verify-content).
                    const FileStat current = statFile(file);
                    // Oversized files are never read: memory per worker stays bounded by --max-file-mb.
                    if (current.size > options.maxFileBytes) { slots[i].oversized = true; continue; }
                    if (cached != entries.end() && !options.verifyContent && cached->second.stat.valid() &&
<<<<<<< HEAD
                        cached->second.stat == statFile(file)) { slots[i].hit = true; continue; }
                    const auto readStart = std::chrono::system_clock::now();
=======
                        cached->second.stat == current) { slots[i].hit = true; continue; }
>>>>>>> cdb85fa (SC-32: Bound per-file memory for tokenized scans)
                    slots[i].stat = readSnapshot(file, buffer);
                    slots[i].trusted = trustedStat(slots[i].stat, readStart);
                    slots[i].read = true;
                    const uint64_t hash = fingerprintBytes(buffer.data(), buffer.size());
                    if (cached != entries.end() && cached->second.hash == hash) { slots[i].hit = true; continue; }
                    slots[i].scanned = true; slots[i].bytes = buffer.size();
                    slots[i].entry = Entry{hash, matchBuffer(file, buffer, ac, kind, options, normalized), slots[i].trusted};
                } catch (...) {
                    std::lock_guard<std::mutex> lock(failureMutex);
                    if (!failure) failure = std::current_exception();
                    failed = true;
                }
            }
        };
        const size_t workers = std::max<size_t>(1, std::min(options.threads, files.size()));
        std::vector<std::thread> pool;
        try { for (size_t t = 1; t < workers; ++t) pool.emplace_back(work); }
        catch (...) { failed = true; for (auto& thread : pool) thread.join(); throw; }
        work();
        for (auto& thread : pool) thread.join();
        if (failure) std::rethrow_exception(failure);
        for (size_t i = 0; i < files.size(); ++i) {
            if (slots[i].oversized) { oversizedFiles.push_back(files[i]); entries.erase(files[i]); continue; }
            if (slots[i].read) { ++readFiles; readBytes += slots[i].stat.size; }
            if (slots[i].hit) { ++cacheHits; if (slots[i].read) entries[files[i]].stat = slots[i].trusted; continue; }
            ++scannedFiles; scannedBytes += slots[i].bytes;
            entries[files[i]] = std::move(slots[i].entry);
        }
        for (const auto& entry : entries) results.insert(results.end(), entry.second.matches.begin(), entry.second.matches.end());
        std::sort(results.begin(), results.end(), [](const Match& a, const Match& b) {
            return std::tie(a.file, a.byteOffset, a.keyword) < std::tie(b.file, b.byteOffset, b.keyword);
        });
        retainedBytes = 0;
        for (const auto& entry : entries) retainedBytes += entryBytes(entry);
        while (retainedBytes > options.indexBytes && !entries.empty()) {
            retainedBytes -= entryBytes(*entries.begin()); entries.erase(entries.begin()); ++evictedFiles;
        }
        if (changedQuery || scannedFiles || previousEntries != entries.size()) saveSnapshot(options.cache, {options.keywords, options.config});
        return results;
    } catch (const std::filesystem::filesystem_error& error) {
        if (error.code() == std::errc::no_such_file_or_directory) throw RetryScan(error.what());
        throw;
    }
};

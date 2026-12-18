#pragma once
// Streaming printer for one-shot searches. See docs/changes/SC-38.md.
//
// Workers hand over each file's raw hits. The printer applies the match mode, profile labels and
// --require-* predicates per file, formats the records straight from the file buffer into a
// per-file string, and writes files in path order as soon as every earlier file is done. No Match
// is kept after its record is written, and there is no global sort: files arrive sorted by path
// and records within a file are ordered here exactly as the full pipeline orders them.
#include "../core/searchSession.h"
#include "cli.h"
#include "matchView.h"
#include "output.h"
#include "ranges.h"
#include "statistics.h"
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unistd.h>

class StreamPrinter : public SearchSession::Stream {
public:
    using Hit = SearchSession::Hit;

    StreamPrinter(const Options& options, const std::vector<std::string>& words) : options(options), words(words) {
        color = options.color == "always" || (options.color == "auto" && isatty(STDOUT_FILENO));
        summary = options.countOnly || options.filesOnly;
        ranges = options.format == "json" || options.format == "jsonl";
        // Ties at one offset are printed in keyword (string) order, as the full pipeline sorts them.
        std::vector<uint32_t> byString(words.size());
        for (uint32_t i = 0; i < byString.size(); ++i) byString[i] = i;
        std::sort(byString.begin(), byString.end(), [&](uint32_t a, uint32_t b) { return words[a] < words[b]; });
        rank.resize(words.size());
        for (uint32_t r = 0; r < byString.size(); ++r) rank[byString[r]] = r;
        // Counting keys: keyword indices, or rule indices when a profile labels matches.
        labels.resize(words.size());
        if (options.rules.empty()) keyNames = words;
        else {
            std::unordered_map<std::string, std::vector<size_t>> byPattern;
            for (size_t i = 0; i < words.size(); ++i) byPattern[words[i]].push_back(i);
            for (uint32_t r = 0; r < options.rules.size(); ++r) {
                keyNames.push_back(options.rules[r].id);
                auto found = byPattern.find(options.rules[r].pattern);
                if (found != byPattern.end()) for (size_t i : found->second) labels[i].push_back(r);
            }
        }
        std::unordered_map<std::string, uint32_t> keyIndex;
        for (uint32_t k = 0; k < keyNames.size(); ++k) keyIndex.emplace(keyNames[k], k);
        for (const auto& id : options.requireAll.empty() ? options.requireAny : options.requireAll) {
            auto found = keyIndex.find(id);
            if (found != keyIndex.end()) requiredKey[id] = found->second;
        }
        keyOccurrences.assign(keyNames.size(), 0); keyFiles.assign(keyNames.size(), 0);
    }

    void begin(const std::vector<std::string>& paths) override {
        files = paths;
        pending.assign(paths.size(), {});
        ready.assign(paths.size(), 0);
        next = 0;
        begun = true;
        write(recordsHeader(summary ? "" : options.format));
    }
    void skip(size_t index) override { complete(index, {}, {}); }

    void file(size_t index, const std::string& text, SearchSession::FileHits&& found, size_t threads) override {
        if (!found.total) { complete(index, {}, {}); return; }
        std::vector<Hit> hits; hits.reserve(found.total);
        for (auto& part : found.hits) hits.insert(hits.end(), part.begin(), part.end());
        select(hits);
        // Profile labels and --require-* predicates, as runRound applies them after selection.
        // Counts go into a per-thread dense array; only the keys this file touched are reset.
        thread_local std::vector<size_t> dense;
        if (dense.size() < keyNames.size()) dense.resize(keyNames.size(), 0);
        std::vector<std::pair<uint32_t, size_t>> counts;  // key -> records in this file
        size_t records = 0;
        const auto count = [&](uint32_t key) { if (dense[key]++ == 0) counts.emplace_back(key, 0); ++records; };
        for (const auto& hit : hits) {
            if (options.rules.empty()) count(hit.id);
            else for (uint32_t rule : labels[hit.id]) count(rule);
        }
        const bool accept = passesRequired(options, [&](const std::string& id) {
            const auto key = requiredKey.find(id);
            return key != requiredKey.end() && dense[key->second] > 0;
        });
        for (auto& entry : counts) { entry.second = dense[entry.first]; dense[entry.first] = 0; }
        if (!accept) { complete(index, {}, {}); return; }
        if (!records) { complete(index, {}, {}); return; }
        std::vector<std::string> out;
        const std::string& path = files[index];
        if (summary) {
            out.push_back(path);
            if (options.countOnly) { out.back() += ':'; appendNumber(out.back(), records); }
            out.back() += '\n';
        } else out = format(path, text, found.bounds, hits, threads);
        complete(index, std::move(out), FileTotals{records, std::move(counts)});
    }

    // Called by a worker before it takes another file: while more than maxPendingBytes wait behind
    // an unfinished earlier file, taking more would only grow them.
    void waitForRoom() override {
        std::unique_lock<std::mutex> lock(mutex);
        room.wait(lock, [&] { return aborted || pendingBytes <= maxPendingBytes; });
    }
    // Wakes waiting workers once the scan has failed: the file they wait behind will never complete.
    void abort() override {
        std::lock_guard<std::mutex> lock(mutex);
        aborted = true;
        room.notify_all();
    }

    // Writes the closing text and returns the number of records printed. After a failed scan this
    // still closes the document, so the output is a well-formed prefix of the full result.
    size_t finish() {
        drain();
        if (begun) write(recordsFooter(summary ? "" : options.format));
        std::fflush(stdout);
        return totals.occurrences;
    }
    StatisticsTotals statistics() const {
        StatisticsTotals out; out.occurrences = totals.occurrences; out.files = totals.files;
        for (size_t k = 0; k < keyNames.size(); ++k) {
            out.keywords[keyNames[k]] = keyOccurrences[k];
            if (keyFiles[k]) out.keywordFiles[keyNames[k]] = keyFiles[k];
        }
        return out;
    }

private:
    bool begun = false;
    struct FileTotals { size_t records = 0; std::vector<std::pair<uint32_t, size_t>> counts; };
    const Options& options;
    const std::vector<std::string>& words;
    bool color = false, summary = false, ranges = false;
    std::vector<uint32_t> rank;
    std::vector<std::vector<uint32_t>> labels;  // keyword -> rules that label it
    std::vector<std::string> keyNames;
    std::unordered_map<std::string, uint32_t> requiredKey;  // --require-* id -> key
    std::vector<size_t> keyOccurrences, keyFiles;
    std::vector<std::string> files;
    static constexpr size_t maxPendingBytes = size_t(16) << 20;
    std::mutex mutex;
    std::condition_variable room;
    std::vector<std::vector<std::string>> pending;  // per file, its output in chunks
    std::vector<char> ready;
    size_t next = 0, pendingBytes = 0;
    bool writing = false, aborted = false;
    bool firstRecord = true;
    StatisticsTotals totals;

    static void write(const std::string& data) { if (!data.empty()) std::fwrite(data.data(), 1, data.size(), stdout); }

    // Match-mode selection on one file's hits, in the order the full pipeline prints them.
    void select(std::vector<Hit>& hits) const {
        if (options.matchMode == "all") {
            // Already sorted by start; order equal starts by keyword string.
            for (size_t i = 0; i < hits.size();) {
                size_t j = i + 1;
                while (j < hits.size() && hits[j].start == hits[i].start) ++j;
                if (j - i > 1) std::sort(hits.begin() + i, hits.begin() + j, [&](const Hit& a, const Hit& b) { return rank[a.id] < rank[b.id]; });
                i = j;
            }
            return;
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
            if (a.start != b.start) return a.start < b.start;
            if (a.end - a.start != b.end - b.start) return a.end - a.start > b.end - b.start;
            return a.id < b.id;
        });
        Selection selection{options.matchMode == "longest-per-start"};
        size_t kept = 0;
        for (const Hit& hit : hits) if (selection.keep(hit.start, hit.end - hit.start)) hits[kept++] = hit;
        hits.resize(kept);
    }

    // Records for one file, one string per slice, formatted in parallel.
    std::vector<std::string> format(const std::string& path, const std::string& text, const std::vector<size_t>& sliceBounds,
                       const std::vector<Hit>& hits, size_t threads) const {
        const size_t chunks = sliceBounds.size() - 1;
        std::vector<size_t> first(chunks + 1, hits.size());  // first hit of each chunk
        for (size_t c = 0, h = 0; c < chunks; ++c) {
            while (h < hits.size() && hits[h].start < sliceBounds[c]) ++h;
            first[c] = h;
        }
        const auto starts = SearchSession::sliceStarts(text, sliceBounds, threads, ranges);
        std::vector<std::string> parts(chunks);
        const bool json = options.format == "json";
        parallelFor(chunks, threads, [&](size_t c) {
            std::string out;
            Match m; m.file = path;
            size_t line = starts[c].line, lineStart = starts[c].lineStart, cursor = sliceBounds[c];
            RangeWalker walker = starts[c].walker;
            for (size_t h = first[c]; h < first[c + 1]; ++h) {
                const Hit& hit = hits[h];
                while (cursor < hit.start) {
                    const void* nl = std::memchr(text.data() + cursor, '\n', hit.start - cursor);
                    if (!nl) { cursor = hit.start; break; }
                    cursor = static_cast<const char*>(nl) - text.data() + 1; ++line; lineStart = cursor;
                }
                const size_t length = hit.end - hit.start;
                m.byteOffset = hit.start; m.keyword = words[hit.id];
                m.line = line; m.column = hit.start - lineStart + 1;
                m.length = length != m.keyword.size() ? length : 0;
                m.text.assign(text, hit.start, length);
                m.context.clear(); appendContext(m.context, text, hit.start, length, 30);
                if (ranges) {
                    walker.advanceTo(text, hit.start);
                    m.validUtf8 = walker.valid && walker.pos == hit.start;
                    m.startLine = walker.line; m.startCharacter = walker.character;
                    RangeWalker endWalker = walker;
                    endWalker.advanceTo(text, hit.end);
                    m.validUtf8 = m.validUtf8 && endWalker.valid && endWalker.pos == hit.end;
                    m.endLine = endWalker.line; m.endCharacter = endWalker.character;
                }
                if (options.rules.empty()) { if (json) out += ','; appendRecord(out, m, options.format, color); }
                else for (uint32_t r : labels[hit.id]) {
                    m.id = options.rules[r].id; m.tag = options.rules[r].tag;
                    if (json) out += ',';
                    appendRecord(out, m, options.format, color);
                }
            }
            parts[c] = std::move(out);
        });
        return parts;
    }

    // Records each file's output and writes every file whose predecessors are all done. One thread
    // at a time writes, outside the lock, so workers never wait on a slow reader.
    void complete(size_t index, std::vector<std::string>&& out, FileTotals&& fileTotals) {
        std::unique_lock<std::mutex> lock(mutex);
        if (fileTotals.records) {
            totals.occurrences += fileTotals.records;
            totals.files[files[index]] = fileTotals.records;
            for (const auto& count : fileTotals.counts) { keyOccurrences[count.first] += count.second; ++keyFiles[count.first]; }
        }
        for (const auto& chunk : out) pendingBytes += chunk.size();
        pending[index] = std::move(out); ready[index] = 1;
    }
    // Writes every file that is ready in path order, outside the lock. One caller writes at a time.
    void drain() override {
        std::unique_lock<std::mutex> lock(mutex);
        if (!writing) {
            writing = true;
            while (next < ready.size() && ready[next]) {
                std::vector<std::vector<std::string>> batch;
                while (next < ready.size() && ready[next]) batch.push_back(std::move(pending[next++]));
                lock.unlock();
                size_t written = 0;
                for (const auto& chunks : batch)
                    for (const auto& chunk : chunks) {
                        if (chunk.empty()) continue;
                        written += chunk.size();
                        // json records carry a leading comma; the first one printed drops it.
                        if (!summary && options.format == "json" && firstRecord) std::fwrite(chunk.data() + 1, 1, chunk.size() - 1, stdout);
                        else write(chunk);
                        firstRecord = false;
                    }
                lock.lock();
                pendingBytes -= written;
                room.notify_all();
            }
            writing = false;
        }
    }
};

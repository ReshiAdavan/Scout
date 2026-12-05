#pragma once
// Human-oriented terminal output: matches grouped by file, whole source lines
// with highlighted matches, optional surrounding lines, and a summary footer.
// See docs/changes/SC-26.md.
#include "output.h"
#include <map>
#include <set>
#include <sys/ioctl.h>
#include <unistd.h>

namespace pretty {

inline const char* const kPalette[] = {"\033[1;31m", "\033[1;33m", "\033[1;34m", "\033[1;35m", "\033[1;36m", "\033[1;32m"};
inline const char* const kReset = "\033[0m";
inline const char* const kFile = "\033[1;35m";
inline const char* const kLineNo = "\033[32m";
inline const char* const kDim = "\033[2m";

inline size_t terminalWidth() {
    struct winsize ws{};
    if (isatty(STDOUT_FILENO) && ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col) return ws.ws_col;
    if (const char* columns = std::getenv("COLUMNS")) { const long n = std::atol(columns); if (n > 20) return size_t(n); }
    return 0;  // unknown: never trim
}

// Stable colour per label (configured ID, or the literal for plain keyword files).
inline std::string label(const Match& m) { return m.id.empty() ? m.keyword : m.id; }

struct Span { size_t start, end; std::string color; };

// Moves `pos` back to the start of a UTF-8 sequence so trimming never splits a character.
inline size_t charBoundary(const std::string& text, size_t pos) {
    while (pos > 0 && pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80) --pos;
    return pos;
}

// Renders one source line, highlighting spans and trimming to `budget` bytes around the first span.
inline std::string renderLine(std::string line, std::vector<Span> spans, bool color, size_t budget) {
    // Control bytes could drive the terminal; show them as '?' (one byte, so span offsets hold).
    for (auto& c : line) if (c == '\t') c = ' '; else if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
    size_t from = 0, to = line.size();
    bool cutLeft = false, cutRight = false;
    if (budget && line.size() > budget) {
        // Reserve one column for each ellipsis so the rendered line never exceeds the budget.
        const size_t room = budget > 2 ? budget - 2 : 1;
        const size_t anchor = spans.empty() ? 0 : spans.front().start;
        from = charBoundary(line, anchor > room / 4 ? anchor - room / 4 : 0);
        to = charBoundary(line, std::min(line.size(), from + room));
        if (to <= from) to = std::min(line.size(), from + 1);
        cutLeft = from > 0; cutRight = to < line.size();
    }
    std::string out = cutLeft ? "…" : "";
    size_t pos = from;
    for (const auto& span : spans) {
        const size_t s = std::max(span.start, pos), e = std::min(span.end, to);
        if (s >= e) continue;
        out.append(line, pos, s - pos);
        if (color) out += span.color;
        out.append(line, s, e - s);
        if (color) out += kReset;
        pos = e;
    }
    if (pos < to) out.append(line, pos, to - pos);
    if (cutRight) out += "…";
    return out;
}

inline bool readWhole(const std::string& path, std::string& text) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    text.assign(std::istreambuf_iterator<char>(in), {});
    return !in.bad();
}

inline void printFile(const std::string& file, const std::vector<const Match*>& matches, const Options& options,
                      const std::map<std::string, std::string>& colors, bool color, size_t width, std::ostream& out) {
    out << (color ? kFile : "") << file << (color ? kReset : "") << '\n';
    std::string text;
    std::map<size_t, std::vector<const Match*>> byLine;
    for (const auto* m : matches) byLine[m->line].push_back(m);
    if (!readWhole(file, text)) {  // file vanished since the scan: fall back to stored context
        for (const auto& entry : byLine)
            for (const auto* m : entry.second) out << "  " << m->line << ':' << m->column << ": " << escapeControl(m->context) << '\n';
        return;
    }
    std::vector<size_t> starts{0};
    for (size_t i = 0; i < text.size(); ++i) if (text[i] == '\n') starts.push_back(i + 1);
    if (starts.size() > 1 && starts.back() == text.size()) starts.pop_back();  // no phantom line after a final newline
    const size_t lineCount = starts.size();
    auto lineText = [&](size_t line) {  // one-based
        const size_t s = starts[line - 1], e = line < lineCount ? starts[line] : text.size();
        std::string value = text.substr(s, e - s);
        if (!value.empty() && value.back() == '\n') value.pop_back();
        if (!value.empty() && value.back() == '\r') value.pop_back();
        return value;
    };
    std::set<size_t> shown;
    for (const auto& entry : byLine) {
        const size_t line = entry.first;
        if (line > lineCount) continue;
        for (size_t l = line > options.contextBefore ? line - options.contextBefore : 1; l <= std::min(lineCount, line + options.contextAfter); ++l) shown.insert(l);
    }
    const size_t numberWidth = std::to_string(shown.empty() ? 1 : *shown.rbegin()).size();
    size_t previous = 0;
    for (size_t line : shown) {
        if (previous && line != previous + 1) out << (color ? kDim : "") << "  --" << (color ? kReset : "") << '\n';
        previous = line;
        const std::string number = std::to_string(line);
        const std::string pad(numberWidth - number.size(), ' ');
        auto hit = byLine.find(line);
        std::string prefix;
        std::vector<Span> spans;
        if (hit != byLine.end()) {
            const auto& first = *hit->second.front();
            prefix = pad + number + ":" + std::to_string(first.column) + ":";
            for (const auto* m : hit->second) {
                const size_t start = m->column - 1;
                auto c = colors.find(label(*m));
                spans.push_back({start, start + matchLength(*m), c == colors.end() ? kPalette[0] : c->second});
            }
            std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.start < b.start; });
            out << "  " << (color ? kLineNo : "") << prefix << (color ? kReset : "");
        } else {
            prefix = pad + number + "-";
            out << "  " << (color ? kDim : "") << prefix << (color ? kReset : "");
        }
        const size_t used = 2 + prefix.size() + 1;
        out << ' ' << renderLine(lineText(line), spans, color, width ? (width > used + 1 ? width - used : 1) : 0) << '\n';
    }
}

inline std::map<std::string, std::string> colorMap(const std::vector<Match>& matches, const Options& options,
                                                   const std::vector<std::string>& words) {
    std::vector<std::string> order;
    if (!options.rules.empty()) for (const auto& r : options.rules) order.push_back(r.id);
    else order = words;
    std::map<std::string, std::string> colors;
    for (size_t i = 0; i < order.size(); ++i) colors.emplace(order[i], kPalette[i % (sizeof kPalette / sizeof *kPalette)]);
    for (const auto& m : matches) colors.emplace(label(m), kPalette[0]);
    return colors;
}

inline void printPretty(const std::vector<Match>& matches, const Options& options, const std::vector<std::string>& words,
                        std::ostream& out = std::cout) {
    const bool color = options.color == "always" || (options.color == "auto" && isatty(STDOUT_FILENO));
    const auto colors = colorMap(matches, options, words);
    const size_t width = terminalWidth();
    std::vector<const Match*> group;
    for (size_t i = 0; i <= matches.size(); ++i) {
        if (i == matches.size() || (!group.empty() && matches[i].file != group.front()->file)) {
            if (!group.empty()) { printFile(group.front()->file, group, options, colors, color, width, out); out << '\n'; }
            group.clear();
        }
        if (i < matches.size()) group.push_back(&matches[i]);
    }
    out.flush();
}

inline void printFooter(const std::vector<Match>& matches, const Options& options, const std::vector<std::string>& words,
                        size_t searchedFiles, double elapsedMs, std::ostream& out = std::cout) {
    const bool color = options.color == "always" || (options.color == "auto" && isatty(STDOUT_FILENO));
    std::set<std::string> files; std::map<std::string, size_t> perLabel;
    for (const auto& m : matches) { files.insert(m.file); ++perLabel[label(m)]; }
    char seconds[32]; std::snprintf(seconds, sizeof seconds, "%.2f s", elapsedMs / 1000.0);
    auto plural = [](size_t n, const std::string& word) { return std::to_string(n) + " " + word + (n == 1 ? "" : word.back() == 'h' ? "es" : "s"); };
    if (matches.empty()) out << "No matches";
    else out << plural(matches.size(), "match") << " in " << plural(files.size(), "file");
    out << " (" << plural(searchedFiles, "file") << " searched, " << seconds << ")\n";
    if (perLabel.size() > 1) {
        const auto colors = colorMap(matches, options, words);
        std::vector<std::pair<std::string, size_t>> ranked(perLabel.begin(), perLabel.end());
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        out << ' ';
        for (const auto& entry : ranked)
            out << ' ' << (color ? colors.at(entry.first) : "") << entry.first << (color ? kReset : "") << ' ' << entry.second;
        out << '\n';
    }
    out.flush();
}

// --count: matches per file. --files-with-matches: one path per matching file.
inline void printSummaryLines(const std::vector<Match>& matches, const Options& options, std::ostream& out = std::cout) {
    std::vector<std::pair<std::string, size_t>> counts;
    for (const auto& m : matches) {
        if (counts.empty() || counts.back().first != m.file) counts.emplace_back(m.file, 0);
        ++counts.back().second;
    }
    for (const auto& entry : counts) {
        out << entry.first;
        if (options.countOnly) out << ':' << entry.second;
        out << '\n';
    }
    out.flush();
}

}  // namespace pretty

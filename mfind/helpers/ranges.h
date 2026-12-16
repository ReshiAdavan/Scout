#pragma once
#include "unicode.h"
#include "../core/match.h"
#include <tuple>
// Walks UTF-8 text the way editors count positions: lines split at \n, \r or \r\n, and
// UTF-16 code units within a line. Invalid bytes count as one unit and clear `valid` for
// everything after them. The walk visits a deterministic set of positions, so it can be
// started at any visited position with the right state (see rangeSync) and split across threads.
struct RangeWalker {
    size_t pos = 0, line = 0, character = 0;
    bool valid = true;
    void advanceTo(const std::string& text, size_t offset) {
        while (pos < offset && pos < text.size()) {
            size_t n = utf8Length(text, pos);
            if (!n) { valid = false; n = 1; }
            if (text[pos] == '\r') {
                n = pos + 1 < text.size() && text[pos+1] == '\n' ? 2 : 1;
                ++line; character = 0;
            } else if (text[pos] == '\n') { ++line; character = 0; }
            else character += n == 4 ? 2 : 1;
            pos += n;
        }
    }
};

// The first position >= s that a walk from the start of `text` visits.
inline size_t rangeSync(const std::string& text, size_t s) {
    if (s == 0 || s >= text.size()) return std::min(s, text.size());
    if (text[s - 1] == '\r' && text[s] == '\n') return s + 1;
    // A lead byte is never inside another valid sequence, so it is always visited.
    for (size_t k = 1; k <= 3 && k <= s; ++k) {
        const unsigned char c = text[s - k];
        if (c >= 0xc0) { const size_t n = utf8Length(text, s - k); return n > k ? s - k + n : s; }
        if (c < 0x80) break;
    }
    return s;
}

// Sets start/end line, character and validUtf8 on `matches` (any order), continuing `walker`.
inline void annotateRanges(std::vector<Match>& matches, const std::string& text, RangeWalker walker) {
    std::vector<std::tuple<size_t, size_t, bool>> endpoints;
    endpoints.reserve(matches.size() * 2);
    for (size_t i = 0; i < matches.size(); ++i) {
        endpoints.emplace_back(matches[i].byteOffset, i, false);
        endpoints.emplace_back(matches[i].byteOffset + matchLength(matches[i]), i, true);
    }
    std::sort(endpoints.begin(), endpoints.end());
    for (const auto& endpoint : endpoints) {
        const size_t offset = std::get<0>(endpoint);
        walker.advanceTo(text, offset);
        auto& match = matches[std::get<1>(endpoint)];
        match.validUtf8 = match.validUtf8 && walker.valid && walker.pos == offset;
        if (std::get<2>(endpoint)) { match.endLine = walker.line; match.endCharacter = walker.character; }
        else { match.startLine = walker.line; match.startCharacter = walker.character; }
    }
}
inline void annotateRanges(std::vector<Match>& matches, const std::string& text) { annotateRanges(matches, text, RangeWalker{}); }

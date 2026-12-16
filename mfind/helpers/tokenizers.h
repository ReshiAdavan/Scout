#pragma once
// Scout's own tokenizers (ADR-002). A tokenizer normalizes a buffer into the byte
// string the matcher sees and records, for every normalized byte, the original
// byte span of the character that produced it, so matches map back to exact
// original offsets. Only Unicode *data* is external (unicodeTables.h); decoding,
// folding and boundary rules are implemented here.
#include "unicode.h"
#include "unicodeTables.h"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace tok {

enum class Kind { Bytes, Unicode, Ident };

inline Kind parse(const std::string& name) {
    if (name == "bytes") return Kind::Bytes;
    if (name == "unicode") return Kind::Unicode;
    if (name == "ident") return Kind::Ident;
    throw std::runtime_error("Unknown tokenizer: " + name + " (expected bytes, unicode or ident)");
}

// ---- Unicode primitives -------------------------------------------------------

// Decodes the UTF-8 sequence at i. Returns its length, or 0 for an invalid byte.
inline size_t decode(const std::string& s, size_t i, uint32_t& cp) {
    const size_t n = utf8Length(s, i);
    const unsigned char c = s[i];
    if (n == 1) cp = c;
    else if (n == 2) cp = (c & 0x1fu) << 6 | (s[i + 1] & 0x3fu);
    else if (n == 3) cp = (c & 0x0fu) << 12 | (s[i + 1] & 0x3fu) << 6 | (s[i + 2] & 0x3fu);
    else if (n == 4) cp = (c & 0x07u) << 18 | (s[i + 1] & 0x3fu) << 12 | (s[i + 2] & 0x3fu) << 6 | (s[i + 3] & 0x3fu);
    return n;
}

inline void encode(uint32_t cp, std::string& out) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xc0 | cp >> 6); out += static_cast<char>(0x80 | (cp & 0x3f)); }
    else if (cp < 0x10000) { out += static_cast<char>(0xe0 | cp >> 12); out += static_cast<char>(0x80 | (cp >> 6 & 0x3f)); out += static_cast<char>(0x80 | (cp & 0x3f)); }
    else { out += static_cast<char>(0xf0 | cp >> 18); out += static_cast<char>(0x80 | (cp >> 12 & 0x3f)); out += static_cast<char>(0x80 | (cp >> 6 & 0x3f)); out += static_cast<char>(0x80 | (cp & 0x3f)); }
}

// Unicode simple case folding (one code point to one code point).
inline uint32_t simpleFold(uint32_t cp) {
    if (cp < 0x80) return cp >= 'A' && cp <= 'Z' ? cp + 32 : cp;
    size_t lo = 0, hi = unicode_tables::kFoldCount;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (unicode_tables::kFold[mid][0] < cp) lo = mid + 1; else hi = mid;
    }
    return lo < unicode_tables::kFoldCount && unicode_tables::kFold[lo][0] == cp ? unicode_tables::kFold[lo][1] : cp;
}

// Letters, marks, decimal digits and connector punctuation.
inline bool isWordCodePoint(uint32_t cp) {
    if (cp < 0x80) return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') || cp == '_';
    size_t lo = 0, hi = unicode_tables::kWordCount;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (unicode_tables::kWord[mid][1] < cp) lo = mid + 1; else hi = mid;
    }
    return lo < unicode_tables::kWordCount && unicode_tables::kWord[lo][0] <= cp;
}

// Is there a word character ending just before byte `pos`? Invalid bytes are not word characters.
inline bool wordBefore(const std::string& s, size_t pos) {
    if (pos == 0) return false;
    size_t start = pos - 1;
    for (size_t back = 0; back < 3 && start > 0 && (static_cast<unsigned char>(s[start]) & 0xc0) == 0x80; ++back) --start;
    uint32_t cp = 0;
    const size_t n = decode(s, start, cp);
    return n && start + n == pos && isWordCodePoint(cp);
}

inline bool wordAt(const std::string& s, size_t pos) {
    if (pos >= s.size()) return false;
    uint32_t cp = 0;
    return decode(s, pos, cp) && isWordCodePoint(cp);
}

// ---- Identifier primitives ----------------------------------------------------

inline bool isAlnum(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
inline bool isUpper(char c) { return c >= 'A' && c <= 'Z'; }
inline bool isLower(char c) { return c >= 'a' && c <= 'z'; }
inline bool isDigit(char c) { return c >= '0' && c <= '9'; }
inline bool isSeparator(char c) { return c == '_' || c == '-'; }

// A separator joins an identifier only when both neighbours are ASCII alphanumerics.
inline bool joiningSeparator(const std::string& s, size_t i) {
    return isSeparator(s[i]) && i > 0 && i + 1 < s.size() && isAlnum(s[i - 1]) && isAlnum(s[i + 1]);
}

// Identifier continues across the gap between bytes pos-1 and pos.
inline bool identifierJoined(const std::string& s, size_t pos) {
    if (pos == 0 || pos >= s.size()) return false;
    const char a = s[pos - 1], b = s[pos];
    if ((isAlnum(a) || a == '_') && (isAlnum(b) || b == '_')) return true;
    if (a == '-' && joiningSeparator(s, pos - 1)) return true;
    if (b == '-' && joiningSeparator(s, pos)) return true;
    return false;
}

// Sub-word edge between bytes pos-1 and pos: identifier edge, separator, lower->Upper,
// acronym end (HTTPServer: before the 'S'), or letter<->digit.
inline bool subwordEdge(const std::string& s, size_t pos) {
    if (!identifierJoined(s, pos)) return true;
    const char a = s[pos - 1], b = s[pos];
    if (isSeparator(a) || isSeparator(b)) return true;
    if ((isLower(a) || isDigit(a)) && isUpper(b)) return true;
    if (isUpper(a) && isUpper(b) && pos + 1 < s.size() && isLower(s[pos + 1])) return true;
    if (isDigit(a) != isDigit(b)) return true;
    return false;
}

// ---- Normalization -----------------------------------------------------------

// Normalized text plus a map from each normalized byte back to the original span of
// the character behind it. The map is stored as runs of characters that share an
// encoded length on both sides and sit back to back in the original, so ASCII-heavy
// text costs a few bytes per run instead of 8 bytes per input byte (SC-32).
struct Normalized {
    // 16 bytes: the original offset shares a word with both unit lengths (1..4 bytes, 3 bits each).
    struct Run {
        uint64_t norm, packed;
        uint64_t orig() const { return packed >> 6; }
        uint8_t normUnit() const { return uint8_t(packed & 7); }
        uint8_t origUnit() const { return uint8_t((packed >> 3) & 7); }
    };
    std::string text;
    std::vector<Run> runs;
    void clear() { text.clear(); runs.clear(); }
    // Appends one character: `bytes` (normalized encoding) standing for original bytes [a, b).
    void push(const char* bytes, size_t length, size_t a, size_t b) {
        const uint64_t normUnit = length, origUnit = b - a;
        bool extends = false;
        if (!runs.empty()) {
            const Run& last = runs.back();
            const uint64_t count = (text.size() - last.norm) / last.normUnit();
            extends = last.normUnit() == normUnit && last.origUnit() == origUnit && last.orig() + count * origUnit == a;
        }
        if (!extends) runs.push_back({text.size(), (uint64_t(a) << 6) | (origUnit << 3) | normUnit});
        text.append(bytes, length);
    }
    void push(char c, size_t a, size_t b) { push(&c, 1, a, b); }
    // Original span [from, to) of the character behind normalized byte `k`.
    size_t from(size_t k) const {
        const Run& r = runFor(k);
        return r.orig() + (k - r.norm) / r.normUnit() * r.origUnit();
    }
    size_t to(size_t k) const { return from(k) + runFor(k).origUnit(); }

private:
    const Run& runFor(size_t k) const {
        auto it = std::upper_bound(runs.begin(), runs.end(), k, [](size_t value, const Run& r) { return value < r.norm; });
        return *(it - 1);
    }
};

// Normalizes in[begin, end). `begin` and `end` must be positions a walk from 0 visits
// (character starts); offsets in `out` are offsets into the whole of `in`.
inline void normalizeUnicodeFold(const std::string& in, Normalized& out, size_t begin = 0, size_t end = std::string::npos) {
    end = std::min(end, in.size());
    out.clear(); out.text.reserve(end - std::min(begin, end));
    std::string encoded;
    for (size_t i = begin; i < end;) {
        const unsigned char c = in[i];
        if (c < 0x80) { out.push(c >= 'A' && c <= 'Z' ? char(c + 32) : char(c), i, i + 1); ++i; continue; }
        uint32_t cp = 0;
        const size_t n = decode(in, i, cp);
        if (!n) { out.push(char(c), i, i + 1); ++i; continue; }
        encoded.clear(); encode(simpleFold(cp), encoded);
        out.push(encoded.data(), encoded.size(), i, i + n);
        i += n;
    }
}

inline void normalizeIdent(const std::string& in, Normalized& out, size_t begin = 0, size_t end = std::string::npos) {
    end = std::min(end, in.size());
    out.clear(); out.text.reserve(end - std::min(begin, end));
    for (size_t i = begin; i < end; ++i) {
        if (joiningSeparator(in, i)) continue;
        const char c = in[i];
        out.push(isUpper(c) ? char(c + 32) : c, i, i + 1);
    }
}

inline void normalize(Kind kind, const std::string& in, Normalized& out, size_t begin = 0, size_t end = std::string::npos) {
    if (kind == Kind::Ident) normalizeIdent(in, out, begin, end);
    else normalizeUnicodeFold(in, out, begin, end);
}

inline std::string normalizeKeyword(Kind kind, const std::string& keyword) {
    if (kind == Kind::Unicode)
        for (size_t i = 0; i < keyword.size();) { const size_t n = utf8Length(keyword, i); if (!n) throw std::runtime_error("Keyword is not valid UTF-8: " + keyword); i += n; }
    Normalized n; normalize(kind, keyword, n);
    if (n.text.empty()) throw std::runtime_error("Keyword is empty after tokenization: " + keyword);
    return n.text;
}

// ---- Boundaries on original text ----------------------------------------------

inline bool asciiWord(unsigned char c) { return isAlnum(char(c)) || c == '_'; }

// Whole-word / sub-word acceptance for an original span [start, end).
inline bool acceptSpan(Kind kind, const std::string& text, size_t start, size_t end, bool wholeWord, bool subword) {
    if (subword) return subwordEdge(text, start) && subwordEdge(text, end);
    if (!wholeWord) return true;
    switch (kind) {
        case Kind::Bytes: return !(start && asciiWord(text[start - 1])) && !(end < text.size() && asciiWord(text[end]));
        case Kind::Unicode: return !wordBefore(text, start) && !wordAt(text, end);
        case Kind::Ident: return !identifierJoined(text, start) && !identifierJoined(text, end);
    }
    return true;
}

}  // namespace tok

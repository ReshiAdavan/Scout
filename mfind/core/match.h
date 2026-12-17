#pragma once
// One search result. Offsets, line/column and ranges always refer to original file bytes.
#include <algorithm>
#include <string>
#include <vector>
#include <iostream>

struct Match {
    std::string file;
    size_t byteOffset;
    std::string keyword;
    std::string context;
    size_t line = 1, column = 1;
    std::string text{}, id{}, tag{};
    size_t startLine = 0, startCharacter = 0, endLine = 0, endCharacter = 0;
    bool validUtf8 = true;
    size_t length = 0;  // original bytes matched; 0 means keyword.size() (bytes tokenizer)

    bool operator==(const Match& other) const {
        return file == other.file &&
               byteOffset == other.byteOffset &&
               keyword == other.keyword;
    }
};

inline size_t matchLength(const Match& m) { return m.length ? m.length : m.keyword.size(); }

// Up to contextSize bytes either side of a match, wrapped in "...".
inline void appendContext(std::string& out, const std::string& text, size_t matchPos, size_t matchLength, size_t contextSize) {
    out += "...";
    if (text.empty() || matchPos >= text.size()) return;
    const size_t from = matchPos >= contextSize ? matchPos - contextSize : 0;
    const size_t to = std::min(text.size(), matchPos + matchLength + contextSize);
    out.append(text, from, to - from).append("...");
}

inline std::string extractContext(const std::string& text, size_t matchPos, size_t matchLength, size_t contextSize) {
    std::string out; appendContext(out, text, matchPos, matchLength, contextSize); return out;
}

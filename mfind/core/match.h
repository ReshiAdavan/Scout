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
inline std::string extractContext(const std::string& text, size_t matchPos, size_t matchLength, size_t contextSize) {
    if (text.empty() || matchPos >= text.size()) return "...";

    size_t start = (matchPos >= contextSize) ? (matchPos - contextSize) : 0;
    size_t end = std::min(text.size(), matchPos + matchLength + contextSize);

    if (start > end || end > text.size()) return "...";

    std::string before = (start < matchPos) ? text.substr(start, matchPos - start) : "";
    std::string match = text.substr(matchPos, std::min(matchLength, text.size() - matchPos));
    std::string after = (matchPos + matchLength < end) ? text.substr(matchPos + matchLength, end - (matchPos + matchLength)) : "";

    return "..." + before + match + after + "...";
}

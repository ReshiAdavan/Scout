#pragma once
#include <tuple>
#include "../core/match.h"
#include "cli.h"
#include <iomanip>
#include <sstream>
#include <unistd.h>
#include "unicode.h"
// Formatting appends to a caller's buffer, so the streaming printer (SC-38) and printResults
// share one implementation and a record costs no temporary strings.
inline void appendJsonString(std::string& out, const std::string& value) {
    static const char hex[] = "0123456789abcdef";
    out += '"';
    for (size_t i = 0; i < value.size();) {
        unsigned char c = value[i];
        if (c >= 32 && c < 0x80 && c != '"' && c != '\\') { out += static_cast<char>(c); ++i; continue; }
        size_t n = utf8Length(value, i);
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); ++i; }
        else if (c < 32 || !n) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; ++i; }
        else { out.append(value, i, n); i += n; }
    }
    out += '"';
}
inline std::string jsonString(const std::string& value) { std::string out; out.reserve(value.size() + 2); appendJsonString(out, value); return out; }
// Keeps one record per line in the text format: control characters in context are shown escaped.
inline void appendEscapedControl(std::string& out, const std::string& value) {
    for (unsigned char c : value) {
        if (c == '\n') out += "\\n"; else if (c == '\r') out += "\\r"; else if (c == '\t') out += ' ';
        else if (c < 32 || c == 127) { static const char hex[] = "0123456789abcdef"; out += "\\x"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
}
inline std::string escapeControl(const std::string& value) { std::string out; out.reserve(value.size()); appendEscapedControl(out, value); return out; }
inline void appendCsv(std::string& out, const std::string& value) {
    out += '"';
    for (char c : value) { out += c; if (c == '"') out += '"'; }
    out += '"';
}
inline std::string csvString(const std::string& value) { std::string out; appendCsv(out, value); return out; }
inline void appendNumber(std::string& out, size_t value) {
    char digits[24]; size_t n = 0;
    do { digits[n++] = char('0' + value % 10); value /= 10; } while (value);
    while (n) out += digits[--n];
}
// 0-based line and UTF-16 character range for editors (LSP convention); null when the
// file is not valid UTF-8 up to the match, since editor columns would be ambiguous.
inline std::string rangeJson(const Match& m) {
    if (!m.validUtf8) return "null";
    return "{\"start\":{\"line\":" + std::to_string(m.startLine) + ",\"character\":" + std::to_string(m.startCharacter) +
           "},\"end\":{\"line\":" + std::to_string(m.endLine) + ",\"character\":" + std::to_string(m.endCharacter) + "}}";
}
// Every field appendMatchJson writes. Watch diffs compare records by it, so a field added to the
// exported record goes here too (tests/test_search.cpp checks each Match member).
inline auto exportedFields(const Match& m) {
    return std::tie(m.id, m.tag, m.file, m.keyword, m.byteOffset, m.line, m.column, m.text, m.context,
                    m.validUtf8, m.startLine, m.startCharacter, m.endLine, m.endCharacter);
}
inline void appendMatchJson(std::string& out, const Match& m) {
    out += "{\"id\":"; appendJsonString(out, m.id.empty() ? m.keyword : m.id);
    out += ",\"tag\":"; appendJsonString(out, m.tag);
    out += ",\"file\":"; appendJsonString(out, m.file);
    out += ",\"keyword\":"; appendJsonString(out, m.keyword);
    out += ",\"byteOffset\":"; appendNumber(out, m.byteOffset);
    out += ",\"line\":"; appendNumber(out, m.line);
    out += ",\"column\":"; appendNumber(out, m.column);
    out += ",\"text\":"; appendJsonString(out, m.text);
    out += ",\"context\":"; appendJsonString(out, m.context);
    out += ",\"range\":";
    if (!m.validUtf8) out += "null";
    else {
        out += "{\"start\":{\"line\":"; appendNumber(out, m.startLine); out += ",\"character\":"; appendNumber(out, m.startCharacter);
        out += "},\"end\":{\"line\":"; appendNumber(out, m.endLine); out += ",\"character\":"; appendNumber(out, m.endCharacter); out += "}}";
    }
    out += '}';
}
inline std::string matchJson(const Match& m) { std::string out; appendMatchJson(out, m); return out; }
// One record of the text, editor, jsonl or csv formats, with its newline, or one json array element
// without a separator.
inline void appendRecord(std::string& out, const Match& m, const std::string& format, bool color) {
    if (format == "json") appendMatchJson(out, m);
    else if (format == "jsonl") { appendMatchJson(out, m); out += '\n'; }
    else if (format == "csv") {
        appendCsv(out, m.file); out += ','; appendCsv(out, m.keyword); out += ','; appendNumber(out, m.byteOffset); out += ',';
        appendNumber(out, m.line); out += ','; appendNumber(out, m.column); out += ','; appendCsv(out, m.text); out += ',';
        appendCsv(out, m.context); out += ','; appendCsv(out, m.id.empty() ? m.keyword : m.id); out += ','; appendCsv(out, m.tag); out += '\n';
    } else if (format == "editor") {
        out += m.file; out += ':'; appendNumber(out, m.line); out += ':'; appendNumber(out, m.column); out += ':'; out += m.text; out += '\n';
    } else {
        out += m.file; out += ':'; appendNumber(out, m.line); out += ':'; appendNumber(out, m.column); out += " | ";
        if (color) out += "\033[36m";
        out += m.keyword;
        if (color) out += "\033[0m";
        out += " | "; appendEscapedControl(out, m.context); out += '\n';
    }
}
inline const char* recordsHeader(const std::string& format) {
    return format == "json" ? "{\"matches\":[" : format == "csv" ? "file,keyword,byteOffset,line,column,text,context,id,tag\n" : "";
}
inline const char* recordsFooter(const std::string& format) { return format == "json" ? "]}\n" : ""; }
inline std::string fileUri(const std::string& path) {
    std::ostringstream out; out << "file://";
    for (unsigned char c : std::filesystem::absolute(path).lexically_normal().generic_string()) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string("/-._~").find(c) != std::string::npos) out << c;
        else out << '%' << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << unsigned(c) << std::dec;
    }
    return out.str();
}
inline std::string locationJson(const Match& m) {
    if (!m.validUtf8) throw std::runtime_error("LSP output requires UTF-8 codepoint boundaries: " + m.file);
    return "{\"uri\":" + jsonString(fileUri(m.file)) + ",\"range\":{\"start\":{\"line\":" + std::to_string(m.startLine) +
        ",\"character\":" + std::to_string(m.startCharacter) + "},\"end\":{\"line\":" + std::to_string(m.endLine) +
        ",\"character\":" + std::to_string(m.endCharacter) + "}}}";
}
inline void printResults(const std::vector<Match>& matches, const Options& options, std::ostream& out = std::cout) {
    const bool color = options.color == "always" || (options.color == "auto" && isatty(STDOUT_FILENO));
    if (options.format == "lsp") {
        std::vector<std::string> locations; for (const auto& m : matches) locations.push_back(locationJson(m));
        out << '['; for (size_t i = 0; i < locations.size(); ++i) { if (i) out << ','; out << locations[i]; } out << "]\n"; out.flush(); return;
    }
    std::string buffer = recordsHeader(options.format);
    for (size_t i = 0; i < matches.size(); ++i) {
        if (options.format == "json" && i) buffer += ',';
        appendRecord(buffer, matches[i], options.format, color);
        if (buffer.size() > (1 << 20)) { out.write(buffer.data(), std::streamsize(buffer.size())); buffer.clear(); }
    }
    buffer += recordsFooter(options.format);
    out.write(buffer.data(), std::streamsize(buffer.size()));
    out.flush();
}

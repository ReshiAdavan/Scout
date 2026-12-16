#pragma once
#include "../core/match.h"
#include "cli.h"
#include <iomanip>
#include <sstream>
#include <unistd.h>
#include "unicode.h"
inline std::string jsonString(const std::string& value) {
    static const char hex[] = "0123456789abcdef";
    std::string out; out.reserve(value.size() + 2); out += '"';
    for (size_t i = 0; i < value.size();) {
        unsigned char c = value[i];
        if (c >= 32 && c < 0x80 && c != '"' && c != '\\') { out += static_cast<char>(c); ++i; continue; }
        size_t n = utf8Length(value, i);
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); ++i; }
        else if (c < 32 || !n) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; ++i; }
        else { out.append(value, i, n); i += n; }
    }
    out += '"';
    return out;
}
// Keeps one record per line in the text format: control characters in context are shown escaped.
inline std::string escapeControl(const std::string& value) {
    std::string out; out.reserve(value.size());
    for (unsigned char c : value) {
        if (c == '\n') out += "\\n"; else if (c == '\r') out += "\\r"; else if (c == '\t') out += ' ';
        else if (c < 32 || c == 127) { static const char hex[] = "0123456789abcdef"; out += "\\x"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out;
}
inline std::string csvString(const std::string& value) {
    std::string out = "\"";
    for (char c : value) { out += c; if (c == '"') out += '"'; }
    return out + '"';
}
// 0-based line and UTF-16 character range for editors (LSP convention); null when the
// file is not valid UTF-8 up to the match, since editor columns would be ambiguous.
inline std::string rangeJson(const Match& m) {
    if (!m.validUtf8) return "null";
    return "{\"start\":{\"line\":" + std::to_string(m.startLine) + ",\"character\":" + std::to_string(m.startCharacter) +
           "},\"end\":{\"line\":" + std::to_string(m.endLine) + ",\"character\":" + std::to_string(m.endCharacter) + "}}";
}
inline std::string matchJson(const Match& m) {
    return "{\"id\":" + jsonString(m.id.empty() ? m.keyword : m.id) + ",\"tag\":" + jsonString(m.tag) + ",\"file\":" + jsonString(m.file) + ",\"keyword\":" + jsonString(m.keyword) +
           ",\"byteOffset\":" + std::to_string(m.byteOffset) + ",\"line\":" + std::to_string(m.line) +
           ",\"column\":" + std::to_string(m.column) + ",\"text\":" + jsonString(m.text) +
           ",\"context\":" + jsonString(m.context) + ",\"range\":" + rangeJson(m) + "}";
}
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
    if (options.format == "json") out << "{\"matches\":[";
    if (options.format == "csv") out << "file,keyword,byteOffset,line,column,text,context,id,tag\n";
    for (size_t i = 0; i < matches.size(); ++i) {
        const auto& m = matches[i];
        if (options.format == "json") { if (i) out << ','; out << matchJson(m); }
        else if (options.format == "jsonl") out << matchJson(m) << '\n';
        else if (options.format == "csv") out << csvString(m.file) << ',' << csvString(m.keyword) << ',' << m.byteOffset << ',' << m.line << ',' << m.column << ',' << csvString(m.text) << ',' << csvString(m.context) << ',' << csvString(m.id.empty() ? m.keyword : m.id) << ',' << csvString(m.tag) << '\n';
        else if (options.format == "editor") out << m.file << ':' << m.line << ':' << m.column << ':' << m.text << '\n';
        else out << m.file << ':' << m.line << ':' << m.column << " | " << (color ? "\033[36m" : "") << m.keyword << (color ? "\033[0m" : "") << " | " << escapeControl(m.context) << '\n';
    }
    if (options.format == "json") out << "]}\n";
    out.flush();
}

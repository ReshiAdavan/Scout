#include "test_framework.h"
#include "../helpers/tokenizers.h"

TEST(Tokenizer_DecodeEncodeRoundTrip) {
    for (uint32_t cp : {0x41u, 0xe9u, 0x3a3u, 0x20acu, 0x1f600u, 0x10ffffu}) {
        std::string s; tok::encode(cp, s);
        uint32_t back = 0;
        EXPECT_EQ(tok::decode(s, 0, back), s.size());
        EXPECT_EQ(back, cp);
    }
    uint32_t cp = 0; EXPECT_EQ(tok::decode(std::string("\xff"), 0, cp), size_t(0));
}

TEST(Tokenizer_SimpleFold) {
    EXPECT_EQ(tok::simpleFold('A'), uint32_t('a'));
    EXPECT_EQ(tok::simpleFold(0xC9), uint32_t(0xE9));    // É -> é
    EXPECT_EQ(tok::simpleFold(0x3A3), uint32_t(0x3C3));  // Σ -> σ
    EXPECT_EQ(tok::simpleFold(0x3C2), uint32_t(0x3C3));  // final ς -> σ
    EXPECT_EQ(tok::simpleFold(0x412), uint32_t(0x432));  // Cyrillic В -> в
    EXPECT_EQ(tok::simpleFold(0x1E9E), uint32_t(0xDF));  // ẞ -> ß (simple, not "ss")
    EXPECT_EQ(tok::simpleFold(0x4E2D), uint32_t(0x4E2D));
}

TEST(Tokenizer_UnicodeNormalizationKeepsOriginalSpans) {
    tok::Normalized n;
    const std::string in = "CAF\xc3\x89!\xff";  // CAFÉ!<invalid>
    tok::normalizeUnicodeFold(in, n);
    EXPECT_EQ(n.text, std::string("caf\xc3\xa9!\xff"));
    EXPECT_EQ(n.from(3), size_t(3)); EXPECT_EQ(n.to(4), size_t(5));  // both bytes of é map to É's span
    EXPECT_EQ(n.from(4), size_t(3));
    EXPECT_EQ(n.from(6), size_t(6)); EXPECT_EQ(n.to(6), size_t(7));
}

TEST(Tokenizer_UnicodeWordBoundaries) {
    const std::string s = "na\xc3\xafve na";  // naïve na
    EXPECT_TRUE(tok::wordAt(s, 2));               // ï is a letter
    EXPECT_FALSE(tok::acceptSpan(tok::Kind::Unicode, s, 0, 2, true, false));
    EXPECT_TRUE(tok::acceptSpan(tok::Kind::Bytes, s, 0, 2, true, false));  // ASCII rules see a non-word byte
    EXPECT_TRUE(tok::acceptSpan(tok::Kind::Unicode, s, 7, 9, true, false));
    EXPECT_TRUE(tok::wordBefore(s, 4));
}

TEST(Tokenizer_IdentNormalization) {
    for (const char* spelling : {"getUserName", "get_user_name", "GET_USER_NAME", "get-user-name", "Get_User-Name"})
        EXPECT_EQ(tok::normalizeKeyword(tok::Kind::Ident, spelling), std::string("getusername"));
    EXPECT_EQ(tok::normalizeKeyword(tok::Kind::Ident, "_private"), std::string("_private"));
    EXPECT_EQ(tok::normalizeKeyword(tok::Kind::Ident, "a - b"), std::string("a - b"));
    EXPECT_EQ(tok::normalizeKeyword(tok::Kind::Ident, "foo__bar"), std::string("foo__bar"));
    bool threw = false;
    try { tok::normalizeKeyword(tok::Kind::Ident, ""); } catch (const std::runtime_error&) { threw = true; }
    EXPECT_TRUE(threw);
}

TEST(Tokenizer_SubwordEdges) {
    const std::string s = "parseHTTPServer2Config user_id superuser";
    EXPECT_TRUE(tok::subwordEdge(s, 5));    // parse|HTTP
    EXPECT_TRUE(tok::subwordEdge(s, 9));    // HTTP|Server
    EXPECT_FALSE(tok::subwordEdge(s, 7));   // HT|TP
    EXPECT_TRUE(tok::subwordEdge(s, 15));   // Server|2
    EXPECT_TRUE(tok::subwordEdge(s, 16));   // 2|Config
    EXPECT_TRUE(tok::subwordEdge(s, 27));   // user|_id
    EXPECT_FALSE(tok::subwordEdge(s, 36));  // super|user
}

// SC-32: the run-length offset map agrees with a per-byte reference map on random mixed input.
namespace {
struct ByteMap { std::string text; std::vector<size_t> from, to; };
ByteMap referenceMap(tok::Kind kind, const std::string& in) {
    ByteMap out;
    for (size_t i = 0; i < in.size();) {
        if (kind == tok::Kind::Ident) {
            if (!tok::joiningSeparator(in, i)) { const char c = in[i]; out.text += tok::isUpper(c) ? char(c + 32) : c; out.from.push_back(i); out.to.push_back(i + 1); }
            ++i; continue;
        }
        uint32_t cp = 0; const size_t n = (static_cast<unsigned char>(in[i]) < 0x80) ? 0 : tok::decode(in, i, cp);
        std::string enc;
        if (static_cast<unsigned char>(in[i]) < 0x80) { const char c = in[i]; enc = std::string(1, c >= 'A' && c <= 'Z' ? char(c + 32) : c); }
        else if (!n) enc = std::string(1, in[i]);
        else tok::encode(tok::simpleFold(cp), enc);
        const size_t span = n ? n : 1;
        for (char e : enc) { out.text += e; out.from.push_back(i); out.to.push_back(i + span); }
        i += span;
    }
    return out;
}
}

TEST(Tokenizer_RunMapMatchesPerByteMap) {
    const char* pieces[] = {"a", "Z", "_", "-", " ", "get", "User", "\xc3\x89", "\xc3\xa9", "\xce\xa3", "\xe2\x84\xaa", "\xe4\xb8\xad",
                            "\xf0\x9f\x98\x80", "\xff", "\xc3", "\n", "9", "__", "--x"};
    uint32_t seed = 12345;
    for (int round = 0; round < 400; ++round) {
        std::string in;
        const int count = round % 60;
        for (int i = 0; i < count; ++i) { seed = seed * 1103515245u + 12345u; in += pieces[(seed >> 16) % (sizeof pieces / sizeof *pieces)]; }
        for (tok::Kind kind : {tok::Kind::Unicode, tok::Kind::Ident}) {
            tok::Normalized n; tok::normalize(kind, in, n);
            const ByteMap ref = referenceMap(kind, in);
            EXPECT_EQ(n.text, ref.text);
            if (n.text != ref.text) return;
            for (size_t k = 0; k < n.text.size(); ++k) { EXPECT_EQ(n.from(k), ref.from[k]); EXPECT_EQ(n.to(k), ref.to[k]); }
        }
    }
}

TEST(Tokenizer_RunMapIsSmallForAscii) {
    std::string in; for (int i = 0; i < 10000; ++i) in += "some_identifier(value);\n";
    tok::Normalized n; tok::normalize(tok::Kind::Unicode, in, n);
    EXPECT_EQ(n.runs.size(), size_t(1));  // one identity run for pure ASCII
    tok::normalize(tok::Kind::Ident, in, n);
    EXPECT_TRUE(n.runs.size() <= 10001);  // one break per joining underscore
}

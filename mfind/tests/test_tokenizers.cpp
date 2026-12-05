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
    EXPECT_EQ(n.from[3], uint32_t(3)); EXPECT_EQ(n.to[4], uint32_t(5));  // both bytes of é map to É's span
    EXPECT_EQ(n.from[6], uint32_t(6)); EXPECT_EQ(n.to[6], uint32_t(7));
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

#pragma once
// Teddy: a SIMD literal prefilter for small keyword sets (SC-40). Hand-built for Scout; the idea
// is the one in Intel's Hyperscan and in the Rust aho-corasick crate, the code is not.
//
// Patterns are split into 8 buckets. For each of the first m bytes of every pattern
// (m = min(3, shortest pattern)), two 16-entry tables map a byte's low and high nibble to the
// set of buckets that have a pattern with a byte of that nibble at that position. A vector
// shuffle (pshufb / tbl) looks up 16 or 32 text bytes at once, and AND-ing the lookups over the
// m positions leaves, for every text offset, the buckets whose patterns might start there.
// Candidates are confirmed by comparing the full patterns of those buckets, so the result is
// exactly every (start, pattern) occurrence, the same set the Aho-Corasick matcher reports.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define SCOUT_TEDDY_X86 1
#elif defined(__aarch64__)  // vqtbl1q_u8 and vmaxvq_u8 are AArch64-only; 32-bit ARM uses the scalar kernel
#include <arm_neon.h>
#define SCOUT_TEDDY_NEON 1
#endif

class Teddy {
public:
    static constexpr size_t kMaxPatterns = 64;
    enum class Kernel { Scalar, Ssse3, Avx2, Neon };

    // Returns false (and stays unusable) for keyword sets Teddy does not handle.
    bool build(const std::vector<std::string>& patterns, bool caseInsensitive) {
        ready = false; ignoreCase = caseInsensitive; keywords = patterns;
        if (patterns.empty() || patterns.size() > kMaxPatterns) return false;
        size_t shortest = SIZE_MAX;
        for (const auto& p : patterns) shortest = std::min(shortest, p.size());
        if (shortest == 0) return false;
        width = std::min<size_t>(3, shortest);
        lo = {}; hi = {};
        for (auto& b : buckets) b.clear();
        // Patterns with the same (folded) prefix share a bucket, so one candidate never has to be
        // checked against two buckets for the same reason; distinct prefixes are spread round-robin.
        std::map<std::string, uint8_t> prefixBucket;
        for (uint32_t id = 0; id < patterns.size(); ++id) {
            std::string prefix = patterns[id].substr(0, width);
            for (auto& c : prefix) c = static_cast<char>(fold(static_cast<unsigned char>(c)));
            auto found = prefixBucket.find(prefix);
            if (found == prefixBucket.end()) found = prefixBucket.emplace(prefix, uint8_t(prefixBucket.size() % 8)).first;
            const uint8_t bucket = found->second;
            buckets[bucket].push_back(id);
            for (size_t j = 0; j < width; ++j) {
                const unsigned char c = static_cast<unsigned char>(patterns[id][j]);
                for (unsigned char v : variants(c)) { lo[j][v & 15] |= uint8_t(1u << bucket); hi[j][v >> 4] |= uint8_t(1u << bucket); }
            }
        }
        kernel = detectKernel();
        ready = true;
        return true;
    }
    bool usable() const { return ready; }
    Kernel activeKernel() const { return kernel; }
    void forceKernel(Kernel k) { kernel = k; }  // tests; the kernel must be supported by this CPU
    static Kernel detectKernel() {
#ifdef SCOUT_TEDDY_X86
        __builtin_cpu_init();
        if (__builtin_cpu_supports("avx2")) return Kernel::Avx2;
        if (__builtin_cpu_supports("ssse3")) return Kernel::Ssse3;
        return Kernel::Scalar;
#elif defined(SCOUT_TEDDY_NEON)
        return Kernel::Neon;
#else
        return Kernel::Scalar;
#endif
    }

    // emit(start, patternId) for every occurrence in data[0, size) that starts before the returned
    // offset, in order of start (ties in bucket order). If emit returns bool, false stops the scan.
    // The returned offset is below size only when confirming candidates cost more than an automaton
    // pass would (dense or long-prefix-sharing patterns): the caller scans data[offset, size) with
    // the automaton, which reports exactly the occurrences starting there or later.
    template <class Emit>
    size_t scan(const char* data, size_t size, Emit&& emit) const {
        const auto* bytes = reinterpret_cast<const uint8_t*>(data);
        if (size < width) return size;
        Candidate found[32];  // a kernel stops after the first block with candidates
        size_t pos = 0, work = 0;
        for (;;) {
            const size_t count = vectorCandidates(bytes, size, pos, found);
            for (size_t i = 0; i < count; ++i) {
                if (tooCostly(work, found[i].offset)) return found[i].offset;
                work += kCandidateCost;
                if (!confirm(bytes, size, found[i].offset, found[i].buckets, emit, work)) return size;
            }
            if (!count) break;
        }
        // Tail (and everything, for the scalar kernel): one offset at a time with the same tables.
        for (; pos + width <= size; ++pos) {
            uint8_t b = 0xff;
            for (size_t j = 0; j < width && b; ++j) b &= lo[j][bytes[pos + j] & 15] & hi[j][bytes[pos + j] >> 4];
            if (!b) continue;
            if (tooCostly(work, pos)) return pos;
            work += kCandidateCost;
            if (!confirm(bytes, size, pos, b, emit, work)) return size;
        }
        return size;
    }

    const std::vector<std::string>& getKeywords() const { return keywords; }

private:
    struct Candidate { uint32_t offset; uint8_t buckets; };
    // Confirmation cost, in rough units of a quarter nanosecond: a candidate costs kCandidateCost, each
    // pattern compared kCompareCost plus its length. The automaton costs about kWorkPerByte per byte, so
    // once confirming has cost more than that (after kWorkSlack), the rest of the buffer goes to it.
    // Tuned on the macOS SDK headers: dense sets end level with the automaton instead of over 3x slower.
    static constexpr size_t kCandidateCost = 20, kCompareCost = 4, kWorkPerByte = 8, kWorkSlack = size_t(1) << 12;
    static bool tooCostly(size_t work, size_t offset) { return work > kWorkSlack + kWorkPerByte * offset; }
    using Table = std::array<std::array<uint8_t, 16>, 3>;

    bool ready = false, ignoreCase = false;
    size_t width = 1;
    Kernel kernel = Kernel::Scalar;
    std::vector<std::string> keywords;
    std::array<std::vector<uint32_t>, 8> buckets;
    Table lo{}, hi{};

    unsigned char fold(unsigned char c) const { return ignoreCase && c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
    std::vector<unsigned char> variants(unsigned char c) const {
        if (!ignoreCase) return {c};
        const unsigned char f = fold(c);
        if (f >= 'a' && f <= 'z') return {f, static_cast<unsigned char>(f - ('a' - 'A'))};
        return {c};
    }

    template <class Emit>
    bool confirm(const uint8_t* bytes, size_t size, size_t offset, uint8_t mask, Emit& emit, size_t& work) const {
        while (mask) {
            const unsigned bucket = unsigned(__builtin_ctz(mask)); mask &= uint8_t(mask - 1);
            for (uint32_t id : buckets[bucket]) {
                const std::string& p = keywords[id];
                if (offset + p.size() > size) continue;
                work += kCompareCost + p.size();
                bool equal;
                if (!ignoreCase) equal = std::memcmp(bytes + offset, p.data(), p.size()) == 0;
                else {
                    equal = true;
                    for (size_t j = 0; j < p.size() && equal; ++j) equal = fold(bytes[offset + j]) == fold(static_cast<unsigned char>(p[j]));
                }
                if (!equal) continue;
                if constexpr (std::is_same_v<decltype(emit(size_t{}, uint32_t{})), bool>) { if (!emit(offset, id)) return false; }
                else emit(offset, id);
            }
        }
        return true;
    }

    // Fills `out` with candidates from whole vector blocks starting at `pos` and advances `pos`
    // past the blocks it examined. Returns 0 when no whole block is left (or for the scalar kernel).
    size_t vectorCandidates(const uint8_t* bytes, size_t size, size_t& pos, Candidate* out) const {
        if (size > UINT32_MAX) return 0;  // offsets are 32-bit; such buffers use the scalar loop
        switch (kernel) {
#ifdef SCOUT_TEDDY_X86
            case Kernel::Avx2: return avx2(bytes, size, pos, out);
            case Kernel::Ssse3: return ssse3(bytes, size, pos, out);
#endif
#ifdef SCOUT_TEDDY_NEON
            case Kernel::Neon: return neon(bytes, size, pos, out);
#endif
            default: return 0;
        }
    }

    // Appends the candidates of one block: `masks` holds the bucket set of each offset in it.
    static size_t collect(const uint8_t* masks, size_t lanes, size_t base, Candidate* out, size_t count) {
        for (size_t k = 0; k < lanes; ++k) if (masks[k]) out[count++] = Candidate{uint32_t(base + k), masks[k]};
        return count;
    }

#ifdef SCOUT_TEDDY_X86
    __attribute__((target("avx2")))
    size_t avx2(const uint8_t* bytes, size_t size, size_t& pos, Candidate* out) const {
        const __m256i nibble = _mm256_set1_epi8(0x0f);
        __m256i tlo[3], thi[3];
        for (size_t j = 0; j < width; ++j) {
            tlo[j] = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lo[j].data())));
            thi[j] = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(hi[j].data())));
        }
        size_t count = 0;
        while (pos + 32 + width - 1 <= size) {
            __m256i result = _mm256_set1_epi8(-1);
            for (size_t j = 0; j < width; ++j) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(bytes + pos + j));
                const __m256i l = _mm256_shuffle_epi8(tlo[j], _mm256_and_si256(v, nibble));
                const __m256i h = _mm256_shuffle_epi8(thi[j], _mm256_and_si256(_mm256_srli_epi16(v, 4), nibble));
                result = _mm256_and_si256(result, _mm256_and_si256(l, h));
            }
            const uint32_t zero = uint32_t(_mm256_movemask_epi8(_mm256_cmpeq_epi8(result, _mm256_setzero_si256())));
            if (zero != 0xffffffffu) {
                alignas(32) uint8_t masks[32];
                _mm256_store_si256(reinterpret_cast<__m256i*>(masks), result);
                count = collect(masks, 32, pos, out, count);
            }
            pos += 32;
            if (count) break;
        }
        return count;
    }

    __attribute__((target("ssse3")))
    size_t ssse3(const uint8_t* bytes, size_t size, size_t& pos, Candidate* out) const {
        const __m128i nibble = _mm_set1_epi8(0x0f);
        __m128i tlo[3], thi[3];
        for (size_t j = 0; j < width; ++j) {
            tlo[j] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(lo[j].data()));
            thi[j] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hi[j].data()));
        }
        size_t count = 0;
        while (pos + 16 + width - 1 <= size) {
            __m128i result = _mm_set1_epi8(-1);
            for (size_t j = 0; j < width; ++j) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bytes + pos + j));
                const __m128i l = _mm_shuffle_epi8(tlo[j], _mm_and_si128(v, nibble));
                const __m128i h = _mm_shuffle_epi8(thi[j], _mm_and_si128(_mm_srli_epi16(v, 4), nibble));
                result = _mm_and_si128(result, _mm_and_si128(l, h));
            }
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(result, _mm_setzero_si128())) != 0xffff) {
                alignas(16) uint8_t masks[16];
                _mm_store_si128(reinterpret_cast<__m128i*>(masks), result);
                count = collect(masks, 16, pos, out, count);
            }
            pos += 16;
            if (count) break;
        }
        return count;
    }
#endif

#ifdef SCOUT_TEDDY_NEON
    size_t neon(const uint8_t* bytes, size_t size, size_t& pos, Candidate* out) const {
        const uint8x16_t nibble = vdupq_n_u8(0x0f);
        uint8x16_t tlo[3], thi[3];
        for (size_t j = 0; j < width; ++j) { tlo[j] = vld1q_u8(lo[j].data()); thi[j] = vld1q_u8(hi[j].data()); }
        size_t count = 0;
        while (pos + 16 + width - 1 <= size) {
            uint8x16_t result = vdupq_n_u8(0xff);
            for (size_t j = 0; j < width; ++j) {
                const uint8x16_t v = vld1q_u8(bytes + pos + j);
                const uint8x16_t l = vqtbl1q_u8(tlo[j], vandq_u8(v, nibble));
                const uint8x16_t h = vqtbl1q_u8(thi[j], vshrq_n_u8(v, 4));
                result = vandq_u8(result, vandq_u8(l, h));
            }
            if (vmaxvq_u8(result)) {
                alignas(16) uint8_t masks[16];
                vst1q_u8(masks, result);
                count = collect(masks, 16, pos, out, count);
            }
            pos += 16;
            if (count) break;
        }
        return count;
    }
#endif
};

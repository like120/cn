#include "toy/paint/png.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>

#include "toy/util/profile.hpp"

namespace toy::paint {

namespace {

constexpr std::array<uint32_t, 256> make_crc_table() {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}
constexpr auto kCrcTable = make_crc_table();

void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v >> 24));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// RFC 1951 §3.2.5 length codes 257..285.
struct LenEntry {
    uint16_t base;
    uint8_t extra;
};
constexpr std::array<LenEntry, 29> kLenTable{{
    {3, 0},   {4, 0},   {5, 0},   {6, 0},   {7, 0},   {8, 0},   {9, 0},   {10, 0},
    {11, 1},  {13, 1},  {15, 1},  {17, 1},  {19, 2},  {23, 2},  {27, 2},  {31, 2},
    {35, 3},  {43, 3},  {51, 3},  {59, 3},  {67, 4},  {83, 4},  {99, 4},  {115, 4},
    {131, 5}, {163, 5}, {195, 5}, {227, 5}, {258, 0},
}};
// RFC 1951 §3.2.5 distance codes 0..29.
constexpr std::array<LenEntry, 30> kDistTable{{
    {1, 0},     {2, 0},     {3, 0},     {4, 0},     {5, 1},     {7, 1},     {9, 2},     {13, 2},
    {17, 3},    {25, 3},    {33, 4},    {49, 4},    {65, 5},    {97, 5},    {129, 6},   {193, 6},
    {257, 7},   {385, 7},   {513, 8},   {769, 8},   {1025, 9},  {1537, 9},  {2049, 10}, {3073, 10},
    {4097, 11}, {6145, 11}, {8193, 12}, {12289, 12}, {16385, 13}, {24577, 13},
}};

int length_to_code(int len) {
    static constexpr auto kTable = [] {
        std::array<uint8_t, 259> t{};
        for (int len = 3; len <= 258; ++len) {
            int code = 0;
            for (int i = 28; i >= 0; --i) {
                if (len >= kLenTable[static_cast<size_t>(i)].base) { code = i; break; }
            }
            t[static_cast<size_t>(len)] = static_cast<uint8_t>(code);
        }
        return t;
    }();
    if (len < 3) return 0;
    return kTable[static_cast<size_t>(std::min(len, 258))];
}

int dist_to_code(int dist) {
    if (dist <= 2) return dist - 1;
    const unsigned d = static_cast<unsigned>(dist - 1);
    const int b = std::bit_width(d) - 1;
    return 2 * b + static_cast<int>((d >> (b - 1)) & 1u);
}

// Reverse the lowest `n` bits of `v` (canonical Huffman codes are emitted MSB-first
// into DEFLATE's LSB-first bit stream, RFC 1951 §3.1.1).
uint32_t reverse_bits(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; ++i) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

struct FixedCode {
    uint32_t rev;
    uint8_t bits;
};

const std::array<FixedCode, 288>& fixed_code_table() {
    static const std::array<FixedCode, 288> table = [] {
        std::array<FixedCode, 288> t{};
        for (int sym = 0; sym < 288; ++sym) {
            uint32_t code = 0;
            int bits = 0;
            if (sym <= 143) { code = 0x30u + static_cast<uint32_t>(sym); bits = 8; }
            else if (sym <= 255) { code = 0x190u + static_cast<uint32_t>(sym - 144); bits = 9; }
            else if (sym <= 279) { code = static_cast<uint32_t>(sym - 256); bits = 7; }
            else { code = 0xC0u + static_cast<uint32_t>(sym - 280); bits = 8; }
            t[static_cast<size_t>(sym)] = {reverse_bits(code, bits), static_cast<uint8_t>(bits)};
        }
        return t;
    }();
    return table;
}

const std::array<uint8_t, 32>& dist_rev_table() {
    static const std::array<uint8_t, 32> table = [] {
        std::array<uint8_t, 32> t{};
        for (uint32_t i = 0; i < 32; ++i) t[i] = static_cast<uint8_t>(reverse_bits(i, 5));
        return t;
    }();
    return table;
}

class BitWriter {
public:
    void reserve(size_t n) { out_.reserve(n); }
    void put_bits(uint32_t val, int n) {
        buf_ |= static_cast<uint64_t>(val) << count_;
        count_ += n;
        if (count_ >= 32) {
            const uint32_t word = static_cast<uint32_t>(buf_);
            out_.push_back(static_cast<uint8_t>(word & 0xFFu));
            out_.push_back(static_cast<uint8_t>((word >> 8) & 0xFFu));
            out_.push_back(static_cast<uint8_t>((word >> 16) & 0xFFu));
            out_.push_back(static_cast<uint8_t>((word >> 24) & 0xFFu));
            buf_ >>= 32;
            count_ -= 32;
        }
    }
    void put_fixed_symbol(int sym) {
        const auto fc = fixed_code_table()[static_cast<size_t>(sym)];
        put_bits(fc.rev, fc.bits);
    }
    void align_byte() {
        while (count_ > 0) {
            out_.push_back(static_cast<uint8_t>(buf_ & 0xFFu));
            buf_ >>= 8;
            count_ -= 8;
        }
        buf_ = 0;
        count_ = 0;
    }
    std::vector<uint8_t>& bytes() { return out_; }

private:
    std::vector<uint8_t> out_;
    uint64_t buf_ = 0;
    int count_ = 0;
};

void put_zlib_header(BitWriter& bw, size_t reserve_bytes) {
    auto& b = bw.bytes();
    b.reserve(reserve_bytes + 6);
    // CMF = 0x78 (deflate, 32K window); FLG with FCHECK so (CMF*256+FLG) % 31 == 0, FDICT=0.
    b.push_back(0x78);
    b.push_back(0x9C);
}

std::vector<uint8_t> deflate_stored(std::span<const uint8_t> raw, bool with_zlib_header = false) {
    BitWriter bw;
    if (with_zlib_header) put_zlib_header(bw, raw.size() + 5 * (raw.size() / 65535 + 1));
    size_t pos = 0;
    do {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n == raw.size();
        bw.put_bits(last ? 1u : 0u, 1);
        bw.put_bits(0u, 2);  // BTYPE = 00 stored
        bw.align_byte();
        auto& b = bw.bytes();
        const uint16_t len = static_cast<uint16_t>(n);
        const uint16_t nlen = static_cast<uint16_t>(~len);
        b.push_back(static_cast<uint8_t>(len & 0xFF));
        b.push_back(static_cast<uint8_t>(len >> 8));
        b.push_back(static_cast<uint8_t>(nlen & 0xFF));
        b.push_back(static_cast<uint8_t>(nlen >> 8));
        b.insert(b.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                 raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
    } while (pos < raw.size());
    return std::move(bw.bytes());
}

std::vector<uint8_t> deflate_fixed_lz77(std::span<const uint8_t> raw,
                                        bool with_zlib_header = false) {
    profile::ScopedTimer timer(&profile::PipelineProfile::deflate_ms);
    BitWriter bw;
    if (with_zlib_header) put_zlib_header(bw, raw.size() / 3 + 64);
    else bw.reserve(raw.size() / 3 + 64);
    bw.put_bits(1u, 1);  // BFINAL
    bw.put_bits(1u, 2);  // BTYPE = 01 fixed Huffman

    constexpr size_t kWindow = 32768;
    constexpr size_t kMask = kWindow - 1;
    constexpr size_t kMaxDist = kWindow - 262;  // zlib MAX_DIST: ring slot never clobbered in-window
    constexpr size_t kHashSize = 1 << 15;
    constexpr int kMaxChain = 96;
    // 128 KiB each -> fits in L2 cache instead of allocating/scanning 4*raw.size() bytes.
    std::vector<int32_t> head(kHashSize, -1);
    std::vector<int32_t> prev(kWindow, -1);
    const uint8_t* data = raw.data();
    const size_t size = raw.size();

    auto hash3 = [&](size_t p) -> uint32_t {
        const uint32_t v = (static_cast<uint32_t>(data[p]) << 16) |
                           (static_cast<uint32_t>(data[p + 1]) << 8) |
                           static_cast<uint32_t>(data[p + 2]);
        return ((v * 0x1E35A7BDu) >> 17) & (kHashSize - 1);
    };
    auto insert = [&](size_t p) {
        if (p + 3 > size) return;
        const uint32_t h = hash3(p);
        prev[p & kMask] = head[h];
        head[h] = static_cast<int32_t>(p);
    };
    auto find_match = [&](size_t p, int& best_len, int& best_dist) {
        best_len = 0;
        best_dist = 0;
        if (p + 3 > size) return;
        int32_t cand = head[hash3(p)];
        const size_t min_pos = p > kMaxDist ? p - kMaxDist : 0;
        int chain = kMaxChain;
        const int max_len = static_cast<int>(std::min<size_t>(258, size - p));
        while (cand >= 0 && static_cast<size_t>(cand) >= min_pos && chain-- > 0) {
            if (best_len >= max_len) break;
            const size_t c = static_cast<size_t>(cand);
            if (data[c + static_cast<size_t>(best_len)] == data[p + static_cast<size_t>(best_len)] &&
                data[c] == data[p] && data[c + 1] == data[p + 1] && data[c + 2] == data[p + 2]) {
                int len = 3;
                // 8-byte XOR + trailing-zero count skips long identical runs at word speed.
                if constexpr (std::endian::native == std::endian::little) {
                    while (len + 8 <= max_len) {
                        uint64_t a = 0, b = 0;
                        std::memcpy(&a, data + c + static_cast<size_t>(len), 8);
                        std::memcpy(&b, data + p + static_cast<size_t>(len), 8);
                        const uint64_t diff = a ^ b;
                        if (diff != 0) {
                            len += static_cast<int>(std::countr_zero(diff) >> 3);
                            break;
                        }
                        len += 8;
                    }
                }
                while (len < max_len && data[c + static_cast<size_t>(len)] == data[p + static_cast<size_t>(len)]) {
                    ++len;
                }
                if (len > best_len) {
                    best_len = len;
                    best_dist = static_cast<int>(p - c);
                    if (len >= 64) break;  // good enough
                }
            }
            cand = prev[static_cast<size_t>(cand) & kMask];
        }
        if (best_len < 3) best_len = 0;
    };

    auto emit_match = [&](int len, int dist) {
        const int lc = length_to_code(len);
        const auto& le = kLenTable[static_cast<size_t>(lc)];
        bw.put_fixed_symbol(257 + lc);
        if (le.extra > 0) bw.put_bits(static_cast<uint32_t>(len - le.base), le.extra);
        const int dc = dist_to_code(dist);
        const auto& de = kDistTable[static_cast<size_t>(dc)];
        bw.put_bits(dist_rev_table()[static_cast<size_t>(dc)], 5);
        if (de.extra > 0) bw.put_bits(static_cast<uint32_t>(dist - de.base), de.extra);
    };
    auto insert_match_interior = [&](size_t start, int len) {
        // Long runs: sample interior positions every 32 bytes so >32 KiB blank spans
        // keep window coverage without hashing every repeated byte.
        if (len < 32) {
            for (int k = 1; k < len; ++k) insert(start + static_cast<size_t>(k));
        } else {
            insert(start + 1);
            insert(start + 2);
            for (int k = 32; k < len; k += 32) insert(start + static_cast<size_t>(k));
        }
    };

    size_t i = 0;
    while (i < size) {
        int len = 0, dist = 0;
        find_match(i, len, dist);
        bool inserted_i = false;
        // 1-step lazy matching improves ratio on repetitive scanlines.
        if (len >= 3 && len < 64 && i + 1 < size) {
            insert(i);
            inserted_i = true;
            int next_len = 0, next_dist = 0;
            find_match(i + 1, next_len, next_dist);
            if (next_len > len + 1) {
                bw.put_fixed_symbol(data[i]);
                ++i;
                len = next_len;
                dist = next_dist;
                inserted_i = false;
            }
        }
        if (len >= 3) {
            if (!inserted_i) insert(i);
            emit_match(len, dist);
            insert_match_interior(i, len);
            i += static_cast<size_t>(len);
        } else {
            bw.put_fixed_symbol(data[i]);
            if (!inserted_i) insert(i);
            ++i;
        }
    }
    bw.put_fixed_symbol(256);  // end of block
    bw.align_byte();
    return std::move(bw.bytes());
}

// ---------------- INFLATE (verification decoder) ----------------
class BitReader {
public:
    explicit BitReader(std::span<const uint8_t> s) : s_(s) {}
    bool bits(int n, uint32_t& out) {
        while (count_ < n) {
            if (pos_ >= s_.size()) return false;
            buf_ |= static_cast<uint64_t>(s_[pos_++]) << count_;
            count_ += 8;
        }
        out = static_cast<uint32_t>(buf_ & ((1ULL << n) - 1));
        buf_ >>= n;
        count_ -= n;
        return true;
    }
    void align_byte() {
        buf_ = 0;
        count_ = 0;
    }
    size_t byte_pos() const { return pos_; }
    bool read_bytes(size_t n, std::vector<uint8_t>& out) {
        if (pos_ + n > s_.size()) return false;
        out.insert(out.end(), s_.begin() + static_cast<std::ptrdiff_t>(pos_),
                   s_.begin() + static_cast<std::ptrdiff_t>(pos_ + n));
        pos_ += n;
        return true;
    }

private:
    std::span<const uint8_t> s_;
    size_t pos_ = 0;
    uint64_t buf_ = 0;
    int count_ = 0;
};

struct Huffman {
    std::array<uint16_t, 16> count{};
    std::vector<uint16_t> symbols;

    bool build(std::span<const uint8_t> lengths) {
        count.fill(0);
        for (uint8_t l : lengths) {
            if (l > 15) return false;
            ++count[l];
        }
        count[0] = 0;
        int left = 1;
        for (int len = 1; len <= 15; ++len) {
            left <<= 1;
            left -= count[static_cast<size_t>(len)];
            if (left < 0) return false;  // over-subscribed
        }
        std::array<uint16_t, 16> offs{};
        for (int len = 1; len < 15; ++len) {
            offs[static_cast<size_t>(len + 1)] =
                static_cast<uint16_t>(offs[static_cast<size_t>(len)] + count[static_cast<size_t>(len)]);
        }
        symbols.assign(lengths.size(), 0);
        for (size_t sym = 0; sym < lengths.size(); ++sym) {
            const uint8_t l = lengths[sym];
            if (l != 0) symbols[offs[l]++] = static_cast<uint16_t>(sym);
        }
        return true;
    }

    int decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            uint32_t bit = 0;
            if (!br.bits(1, bit)) return -1;
            code |= static_cast<int>(bit);
            const int cnt = count[static_cast<size_t>(len)];
            if (code - first < cnt) return symbols[static_cast<size_t>(index + (code - first))];
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return -1;
    }
};

bool inflate_codes(BitReader& br, const Huffman& lit, const Huffman& dist,
                   std::vector<uint8_t>& out, size_t max_output) {
    for (;;) {
        if (out.size() > max_output) return false;
        const int sym = lit.decode(br);
        if (sym < 0) return false;
        if (sym < 256) {
            out.push_back(static_cast<uint8_t>(sym));
        } else if (sym == 256) {
            return true;
        } else {
            if (sym > 285) return false;
            const auto& le = kLenTable[static_cast<size_t>(sym - 257)];
            uint32_t extra = 0;
            if (le.extra && !br.bits(le.extra, extra)) return false;
            const size_t len = le.base + extra;
            const int dsym = dist.decode(br);
            if (dsym < 0 || dsym >= 30) return false;
            const auto& de = kDistTable[static_cast<size_t>(dsym)];
            extra = 0;  // must reset: dist codes 0..3 carry no extra bits
            if (de.extra && !br.bits(de.extra, extra)) return false;
            const size_t d = de.base + extra;
            if (d == 0 || d > out.size()) return false;
            for (size_t k = 0; k < len; ++k) out.push_back(out[out.size() - d]);
        }
    }
}

std::optional<std::vector<uint8_t>> inflate_raw(std::span<const uint8_t> deflated, size_t hint,
                                                size_t max_output = ~size_t{0}) {
    BitReader br(deflated);
    std::vector<uint8_t> out;
    if (hint) out.reserve(hint);
    for (;;) {
        uint32_t final_bit = 0, type = 0;
        if (!br.bits(1, final_bit) || !br.bits(2, type)) return std::nullopt;
        if (type == 0) {
            br.align_byte();
            uint32_t l0 = 0, l1 = 0, nl0 = 0, nl1 = 0;
            if (!br.bits(8, l0) || !br.bits(8, l1) || !br.bits(8, nl0) || !br.bits(8, nl1)) {
                return std::nullopt;
            }
            const uint16_t len = static_cast<uint16_t>(l0 | (l1 << 8));
            const uint16_t nlen = static_cast<uint16_t>(nl0 | (nl1 << 8));
            if (static_cast<uint16_t>(~len) != nlen) return std::nullopt;
            if (out.size() + len > max_output) return std::nullopt;
            if (!br.read_bytes(len, out)) return std::nullopt;
        } else if (type == 1) {
            std::array<uint8_t, 288> ll{};
            for (int i = 0; i <= 143; ++i) ll[static_cast<size_t>(i)] = 8;
            for (int i = 144; i <= 255; ++i) ll[static_cast<size_t>(i)] = 9;
            for (int i = 256; i <= 279; ++i) ll[static_cast<size_t>(i)] = 7;
            for (int i = 280; i <= 287; ++i) ll[static_cast<size_t>(i)] = 8;
            std::array<uint8_t, 32> dl{};
            dl.fill(5);
            Huffman lit, dist;
            if (!lit.build(ll) || !dist.build(dl) || !inflate_codes(br, lit, dist, out, max_output)) {
                return std::nullopt;
            }
        } else if (type == 2) {
            uint32_t hlit = 0, hdist = 0, hclen = 0;
            if (!br.bits(5, hlit) || !br.bits(5, hdist) || !br.bits(4, hclen)) return std::nullopt;
            hlit += 257;
            hdist += 1;
            hclen += 4;
            static constexpr int kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                               11, 4, 12, 3, 13, 2, 14, 1, 15};
            std::array<uint8_t, 19> cl{};
            for (uint32_t i = 0; i < hclen; ++i) {
                uint32_t v = 0;
                if (!br.bits(3, v)) return std::nullopt;
                cl[static_cast<size_t>(kOrder[i])] = static_cast<uint8_t>(v);
            }
            Huffman cl_huff;
            if (!cl_huff.build(cl)) return std::nullopt;
            std::vector<uint8_t> lens;
            lens.reserve(hlit + hdist);
            while (lens.size() < hlit + hdist) {
                const int s = cl_huff.decode(br);
                if (s < 0) return std::nullopt;
                if (s <= 15) {
                    lens.push_back(static_cast<uint8_t>(s));
                } else if (s == 16) {
                    if (lens.empty()) return std::nullopt;
                    uint32_t rep = 0;
                    if (!br.bits(2, rep)) return std::nullopt;
                    const uint8_t prev = lens.back();
                    for (uint32_t k = 0; k < rep + 3; ++k) lens.push_back(prev);
                } else if (s == 17) {
                    uint32_t rep = 0;
                    if (!br.bits(3, rep)) return std::nullopt;
                    for (uint32_t k = 0; k < rep + 3; ++k) lens.push_back(0);
                } else if (s == 18) {
                    uint32_t rep = 0;
                    if (!br.bits(7, rep)) return std::nullopt;
                    for (uint32_t k = 0; k < rep + 11; ++k) lens.push_back(0);
                }
                if (lens.size() > hlit + hdist) return std::nullopt;
            }
            Huffman lit, dist;
            if (!lit.build(std::span<const uint8_t>(lens.data(), hlit)) ||
                !dist.build(std::span<const uint8_t>(lens.data() + hlit, hdist)) ||
                !inflate_codes(br, lit, dist, out, max_output)) {
                return std::nullopt;
            }
        } else {
            return std::nullopt;
        }
        if (final_bit) return out;
    }
}

int paeth_predictor(int a, int b, int c) {
    // |p-a| = |b-c|, |p-b| = |a-c|, |p-c| = |a+b-2c| — avoids computing p and re-subtracting.
    // Branchless selects (identical tie-breaking a > b > c) let GCC -O3 auto-vectorize
    // the entire Paeth scanline loop with SSE2 compares/blends instead of scalar branches.
    const int pa = std::abs(b - c);
    const int pb = std::abs(a - c);
    const int pc = std::abs(a + b - 2 * c);
    const bool take_a = (pa <= pb) & (pa <= pc);
    const bool take_b = (pb <= pc);
    return take_a ? a : (take_b ? b : c);
}

void write_chunk(std::vector<uint8_t>& out, const char type[4], std::span<const uint8_t> data) {
    append_be32(out, static_cast<uint32_t>(data.size()));
    const size_t crc_start = out.size();
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(type),
               reinterpret_cast<const uint8_t*>(type) + 4);
    out.insert(out.end(), data.begin(), data.end());
    const uint32_t crc = crc32(std::span<const uint8_t>(out.data() + crc_start, 4 + data.size()));
    append_be32(out, crc);
}

}  // namespace

uint32_t crc32(std::span<const uint8_t> data, uint32_t seed) {
    uint32_t c = seed ^ 0xFFFFFFFFu;
    for (uint8_t b : data) {
        c = kCrcTable[(c ^ b) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

uint32_t adler32(std::span<const uint8_t> data) {
    uint32_t a = 1, b = 0;
    size_t i = 0;
    // Process in chunks <= 5552 bytes so a,b cannot overflow uint32_t (RFC 1950 §9).
    while (i < data.size()) {
        const size_t end = std::min(data.size(), i + 5552);
        for (; i + 8 <= end; i += 8) {
            const uint32_t d0 = data[i], d1 = data[i + 1], d2 = data[i + 2], d3 = data[i + 3];
            const uint32_t d4 = data[i + 4], d5 = data[i + 5], d6 = data[i + 6], d7 = data[i + 7];
            b += 8 * a + 8 * d0 + 7 * d1 + 6 * d2 + 5 * d3 + 4 * d4 + 3 * d5 + 2 * d6 + d7;
            a += d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7;
        }
        for (; i < end; ++i) {
            a += data[i];
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

std::vector<uint8_t> zlib_compress(std::span<const uint8_t> raw) {
    // Embed the 2-byte zlib header directly in both candidates (+6 total with Adler32 on
    // both sides, so the size comparison `stored < fixed` is unchanged) — zero copy at end.
    auto best = deflate_fixed_lz77(raw, true);
    // Exact stored-block size (5-byte header per <=65535-byte block, empty input = 1 block).
    const size_t stored_size =
        2 + raw.size() + 5 * (raw.empty() ? size_t{1} : (raw.size() + 65534) / 65535);
    // Only materialize the stored copy when fixed Huffman actually lost (incompressible data).
    if (stored_size < best.size()) best = deflate_stored(raw, true);
    append_be32(best, adler32(raw));
    return best;
}

std::optional<std::vector<uint8_t>> zlib_decompress(std::span<const uint8_t> s, size_t hint,
                                                    size_t max_output) {
    if (s.size() < 6) return std::nullopt;
    const uint8_t cmf = s[0], flg = s[1];
    if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7) return std::nullopt;
    if (((static_cast<uint32_t>(cmf) << 8) | flg) % 31u != 0) return std::nullopt;
    if (flg & 0x20u) return std::nullopt;  // preset dictionary unsupported
    const uint32_t expected_adler = read_be32(s.data() + s.size() - 4);
    auto out = inflate_raw(s.subspan(2, s.size() - 6), std::min(hint, max_output), max_output);
    if (!out || adler32(*out) != expected_adler) return std::nullopt;
    return out;
}

std::optional<std::vector<uint8_t>> inflate_deflate_raw(std::span<const uint8_t> deflate_bytes,
                                                        size_t expected_size_hint,
                                                        size_t max_output) {
    return inflate_raw(deflate_bytes, expected_size_hint, max_output);
}

namespace {

// Signed-magnitude heuristic (PNG spec §9.6): abs of wrapped int8 diff == min(d, 256-d).
// Written as unsigned min(d, -d) so GCC -O3 lowers byte SAD reductions to SSE2 psubb +
// pminub + psadbw instead of scalar sign-extension + cmov per byte.
inline uint32_t abs8_u(uint8_t d) {
    return std::min<uint8_t>(d, static_cast<uint8_t>(0u - d));
}

// Evaluates `fn(i)` over [begin, stride) in 512-byte chunks (max chunk SAD = 65536,
// fits in uint32_t). Returns false as soon as `score >= limit`: remaining residuals
// are non-negative, so this filter can never strictly beat the current winner. Exact.
template <typename Fn>
bool eval_filter_chunks(size_t begin, size_t stride, uint8_t* cand, uint64_t& score,
                        uint64_t limit, Fn&& fn) {
    constexpr size_t kChunk = 512;
    if (score >= limit) return false;
    for (size_t c0 = begin; c0 < stride; c0 += kChunk) {
        const size_t c1 = std::min(stride, c0 + kChunk);
        uint32_t cs = 0;
        for (size_t i = c0; i < c1; ++i) {
            const uint8_t d = fn(i);
            cand[i] = d;
            cs += abs8_u(d);
        }
        score += cs;
        if (score >= limit) return false;
    }
    return true;
}

}  // namespace

std::vector<uint8_t> encode_png_rgba8(int width, int height, std::span<const uint8_t> rgba8) {
    profile::ScopedTimer timer(&profile::PipelineProfile::png_encode_ms);
    if (width <= 0 || height <= 0 ||
        rgba8.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4) {
        return {};
    }
    const size_t stride = static_cast<size_t>(width) * 4;  // width >= 1 -> stride >= 4
    const size_t row_bytes = stride + 1;
    const size_t total = row_bytes * static_cast<size_t>(height);
    // Default-initialized (NOT zero-filled) buffers: every byte is written below before
    // zlib_compress reads it, avoiding a redundant 12 MiB memset + page-fault pass.
    std::unique_ptr<uint8_t[]> filtered(new uint8_t[total]);
    std::unique_ptr<uint8_t[]> scratch(new uint8_t[stride]);

    {
        profile::ScopedTimer filter_timer(&profile::PipelineProfile::png_filter_ms);
        for (int y = 0; y < height; ++y) {
            const uint8_t* row = rgba8.data() + static_cast<size_t>(y) * stride;
            const uint8_t* up = y > 0 ? row - stride : nullptr;
            uint8_t* out_row = filtered.get() + static_cast<size_t>(y) * row_bytes;
            uint8_t* best_buf = out_row + 1;
            uint8_t* cand_buf = scratch.get();

            if (up) {
                // Branchless 8-byte equality + nonzero OR scan (auto-vectorizes).
                uint64_t diff_or = 0, pix_or = 0;
                size_t i = 0;
                for (; i + 8 <= stride; i += 8) {
                    uint64_t a, b;
                    std::memcpy(&a, row + i, 8);
                    std::memcpy(&b, up + i, 8);
                    diff_or |= (a ^ b);
                    pix_or |= a;
                }
                if (diff_or == 0) {
                    for (; i < stride; ++i) {
                        diff_or |= uint64_t(row[i] ^ up[i]);
                        pix_or |= row[i];
                    }
                }
                if (diff_or == 0) {
                    // Up residual is all zeros (SAD 0). With strict '<' tie-breaking, an
                    // all-zero row keeps None (0 also scores 0); otherwise Up (2) wins.
                    out_row[0] = (pix_or == 0) ? 0 : 2;
                    std::memset(out_row + 1, 0, stride);
                    continue;
                }
            }

            uint64_t best_score = 0;
            eval_filter_chunks(0, stride, cand_buf, best_score, ~0ULL,
                               [&](size_t i) -> uint8_t { return row[i]; });
            uint8_t best_type = 0;
            std::swap(best_buf, cand_buf);

            for (uint8_t ft = 1; ft <= 4 && best_score > 0; ++ft) {
                uint64_t score = 0;
                bool won = false;
                if (ft == 1) {
                    for (size_t i = 0; i < 4; ++i) {
                        const uint8_t d = row[i];
                        cand_buf[i] = d;
                        score += abs8_u(d);
                    }
                    won = eval_filter_chunks(4, stride, cand_buf, score, best_score,
                                             [&](size_t i) -> uint8_t {
                                                 return static_cast<uint8_t>(row[i] - row[i - 4]);
                                             });
                } else if (ft == 2) {
                    if (!up) continue;  // y == 0: identical to None, strict '<' keeps None
                    won = eval_filter_chunks(0, stride, cand_buf, score, best_score,
                                             [&](size_t i) -> uint8_t {
                                                 return static_cast<uint8_t>(row[i] - up[i]);
                                             });
                } else if (ft == 3) {
                    for (size_t i = 0; i < 4; ++i) {
                        const int pred = up ? (up[i] >> 1) : 0;
                        const uint8_t d = static_cast<uint8_t>(row[i] - pred);
                        cand_buf[i] = d;
                        score += abs8_u(d);
                    }
                    if (up) {
                        won = eval_filter_chunks(4, stride, cand_buf, score, best_score,
                                                 [&](size_t i) -> uint8_t {
                                                     const int pred =
                                                         (int(row[i - 4]) + int(up[i])) >> 1;
                                                     return static_cast<uint8_t>(row[i] - pred);
                                                 });
                    } else {
                        won = eval_filter_chunks(4, stride, cand_buf, score, best_score,
                                                 [&](size_t i) -> uint8_t {
                                                     return static_cast<uint8_t>(
                                                         row[i] - (row[i - 4] >> 1));
                                                 });
                    }
                } else {
                    if (!up) continue;  // y == 0: paeth(a,0,0)==a, identical to Sub
                    for (size_t i = 0; i < 4; ++i) {
                        const uint8_t d = static_cast<uint8_t>(row[i] - up[i]);
                        cand_buf[i] = d;
                        score += abs8_u(d);
                    }
                    won = eval_filter_chunks(4, stride, cand_buf, score, best_score,
                                             [&](size_t i) -> uint8_t {
                                                 const int pred =
                                                     paeth_predictor(row[i - 4], up[i], up[i - 4]);
                                                 return static_cast<uint8_t>(row[i] - pred);
                                             });
                }
                if (won) {  // eval_filter_chunks guarantees score < best_score
                    best_score = score;
                    best_type = ft;
                    std::swap(best_buf, cand_buf);
                }
            }
            out_row[0] = best_type;
            if (best_buf != out_row + 1) std::memcpy(out_row + 1, best_buf, stride);
        }
    }

    std::vector<uint8_t> png;
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    png.reserve(8 + 25 + 12 + total / 3 + 12);
    png.insert(png.end(), std::begin(kSig), std::end(kSig));

    std::vector<uint8_t> ihdr;
    ihdr.reserve(13);
    append_be32(ihdr, static_cast<uint32_t>(width));
    append_be32(ihdr, static_cast<uint32_t>(height));
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(6);  // color type: truecolor with alpha (RGBA8)
    ihdr.push_back(0);  // compression: deflate
    ihdr.push_back(0);  // filter method: adaptive
    ihdr.push_back(0);  // interlace: none
    write_chunk(png, "IHDR", ihdr);

    const auto idat = zlib_compress(std::span<const uint8_t>(filtered.get(), total));
    write_chunk(png, "IDAT", idat);
    write_chunk(png, "IEND", {});
    return png;
}

std::optional<DecodedPng> decode_png_rgba8(std::span<const uint8_t> png) {
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (png.size() < 8 || std::memcmp(png.data(), kSig, 8) != 0) return std::nullopt;
    size_t pos = 8;
    int width = 0, height = 0, depth = 0, ctype = 0, bpp = 0;
    bool got_ihdr = false, got_iend = false;
    std::vector<uint8_t> idat;
    while (pos + 12 <= png.size()) {
        const uint32_t len = read_be32(png.data() + pos);
        if (pos + 12ULL + len > png.size()) return std::nullopt;
        const uint8_t* type = png.data() + pos + 4;
        const uint8_t* data = png.data() + pos + 8;
        const uint32_t stored_crc = read_be32(data + len);
        if (crc32(std::span<const uint8_t>(type, 4ULL + len)) != stored_crc) return std::nullopt;

        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len != 13) return std::nullopt;
            width = static_cast<int>(read_be32(data));
            height = static_cast<int>(read_be32(data + 4));
            depth = data[8];
            ctype = data[9];
            if (depth != 8 || data[10] != 0 || data[11] != 0 || data[12] != 0) return std::nullopt;
            if (ctype == 6) bpp = 4;
            else if (ctype == 2) bpp = 3;
            else return std::nullopt;
            got_ihdr = width > 0 && height > 0;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), data, data + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            got_iend = true;
            break;
        }
        pos += 12ULL + len;
    }
    if (!got_ihdr || !got_iend || idat.empty()) return std::nullopt;

    const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(bpp);
    auto raw = zlib_decompress(idat, (stride + 1) * static_cast<size_t>(height));
    if (!raw || raw->size() != (stride + 1) * static_cast<size_t>(height)) return std::nullopt;

    DecodedPng out;
    out.width = width;
    out.height = height;
    out.rgba8.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4, 0);
    std::vector<uint8_t> prev(stride, 0), cur(stride, 0);
    for (int y = 0; y < height; ++y) {
        const size_t off = static_cast<size_t>(y) * (stride + 1);
        const uint8_t ft = (*raw)[off];
        if (ft > 4) return std::nullopt;
        const uint8_t* src = raw->data() + off + 1;
        for (size_t i = 0; i < stride; ++i) {
            const int a = i >= static_cast<size_t>(bpp) ? cur[i - static_cast<size_t>(bpp)] : 0;
            const int b = prev[i];
            const int c = i >= static_cast<size_t>(bpp) ? prev[i - static_cast<size_t>(bpp)] : 0;
            int pred = 0;
            switch (ft) {
                case 0: pred = 0; break;
                case 1: pred = a; break;
                case 2: pred = b; break;
                case 3: pred = (a + b) / 2; break;
                case 4: pred = paeth_predictor(a, b, c); break;
            }
            cur[i] = static_cast<uint8_t>(src[i] + pred);
        }
        for (int x = 0; x < width; ++x) {
            const size_t si = static_cast<size_t>(x) * static_cast<size_t>(bpp);
            const size_t di = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
            out.rgba8[di] = cur[si];
            out.rgba8[di + 1] = cur[si + 1];
            out.rgba8[di + 2] = cur[si + 2];
            out.rgba8[di + 3] = bpp == 4 ? cur[si + 3] : 255;
        }
        prev.swap(cur);
    }
    return out;
}

bool write_file_bytes(const std::string& path, std::span<const uint8_t> bytes, std::string* error) {
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        if (error) *error = "cannot open for writing: " + path;
        return false;
    }
    const size_t written = std::fwrite(bytes.data(), 1, bytes.size(), fp);
    const bool ok = written == bytes.size() && std::fclose(fp) == 0;
    if (!ok && error) *error = "short write: " + path;
    return ok;
}

}  // namespace toy::paint

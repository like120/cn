// Phase 6 — Hand-written PNG (ISO/IEC 15948) + zlib (RFC 1950) + DEFLATE (RFC 1951).
//
// Zero external dependencies: CRC32, Adler32, LZ77 hash-chain matcher, fixed-Huffman
// DEFLATE encoder (with stored-block fallback), all 5 PNG scanline filters (None,
// Sub, Up, Average, Paeth) chosen per row by minimum sum-of-absolute-differences.
// Also includes a complete INFLATE decoder (stored / fixed / dynamic Huffman) and
// PNG reader used by unit tests to verify bit-exact round trips.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace toy::paint {

uint32_t crc32(std::span<const uint8_t> data, uint32_t seed = 0);
uint32_t adler32(std::span<const uint8_t> data);

// RFC 1950 zlib wrapper around RFC 1951 DEFLATE stream.
std::vector<uint8_t> zlib_compress(std::span<const uint8_t> raw);
std::optional<std::vector<uint8_t>> zlib_decompress(std::span<const uint8_t> zlib_stream,
                                                    size_t expected_size_hint = 0,
                                                    size_t max_output = ~size_t{0});
// Raw RFC 1951 DEFLATE stream (no zlib/gzip wrapper); reused by HTTP gzip decoding.
std::optional<std::vector<uint8_t>> inflate_deflate_raw(std::span<const uint8_t> deflate_bytes,
                                                        size_t expected_size_hint = 0,
                                                        size_t max_output = ~size_t{0});

// Encodes straight (non-premultiplied) RGBA8 pixels into a PNG byte stream.
std::vector<uint8_t> encode_png_rgba8(int width, int height, std::span<const uint8_t> rgba8);

struct DecodedPng {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba8;  // straight RGBA8
};

// Strict PNG decoder for our test suite (8-bit RGB/RGBA, non-interlaced).
std::optional<DecodedPng> decode_png_rgba8(std::span<const uint8_t> png_bytes);

bool write_file_bytes(const std::string& path, std::span<const uint8_t> bytes,
                      std::string* error = nullptr);

}  // namespace toy::paint

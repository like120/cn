// Phase 5 — Pluggable text measurement interface.
//
// Phase 5 uses BuiltinTextMeasurer (deterministic spec-aligned metrics). Phase 6
// substitutes TrueTypeTextMeasurer backed by our hand-written TTF parser so real
// glyph advances drive line breaking without changing the layout algorithm.
#pragma once

#include <cstddef>
#include <string_view>

#include "toy/style/computed.hpp"

namespace toy::layout {

struct FontMetrics {
    double ascent = 0.0;    // above baseline (positive)
    double descent = 0.0;   // below baseline (positive)
    double line_gap = 0.0;  // extra leading in "normal" line height
    double x_height = 0.0;  // for vertical-align: middle

    double normal_line_height() const { return ascent + descent + line_gap; }
};

class TextMeasurer {
public:
    virtual ~TextMeasurer() = default;
    virtual FontMetrics metrics(const style::ComputedStyle& style) const = 0;
    virtual double measure(std::string_view utf8, const style::ComputedStyle& style) const = 0;
    // Longest prefix (at a UTF-8 codepoint boundary) whose width <= max_width.
    // Guaranteed to consume >= 1 codepoint when utf8 is non-empty to guarantee progress.
    virtual size_t fit_prefix(std::string_view utf8, double max_width,
                              const style::ComputedStyle& style) const = 0;
};

// UTF-8 decoding helpers shared by layout, TTF text shaping, and paint.
// Returns code point (U+FFFD on malformed input) and advances `pos`.
uint32_t next_codepoint(std::string_view s, size_t& pos);
bool is_cjk_ideograph(uint32_t cp);
bool is_line_start_prohibited(uint32_t cp);  // basic kinsoku: ，。！？）》」 etc.

class BuiltinTextMeasurer final : public TextMeasurer {
public:
    FontMetrics metrics(const style::ComputedStyle& style) const override;
    double measure(std::string_view utf8, const style::ComputedStyle& style) const override;
    size_t fit_prefix(std::string_view utf8, double max_width,
                      const style::ComputedStyle& style) const override;

    static double codepoint_advance(uint32_t cp, double font_size, bool monospace);
};

}  // namespace toy::layout

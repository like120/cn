#include "toy/layout/text_measurer.hpp"

#include <algorithm>
#include <cmath>

namespace toy::layout {

uint32_t next_codepoint(std::string_view s, size_t& pos) {
    if (pos >= s.size()) return 0;
    const auto b0 = static_cast<uint8_t>(s[pos++]);
    if (b0 < 0x80) return b0;
    int extra = 0;
    uint32_t cp = 0;
    if ((b0 & 0xE0) == 0xC0) { extra = 1; cp = b0 & 0x1F; }
    else if ((b0 & 0xF0) == 0xE0) { extra = 2; cp = b0 & 0x0F; }
    else if ((b0 & 0xF8) == 0xF0) { extra = 3; cp = b0 & 0x07; }
    else return 0xFFFD;

    for (int i = 0; i < extra; ++i) {
        if (pos >= s.size() || (static_cast<uint8_t>(s[pos]) & 0xC0) != 0x80) {
            return 0xFFFD;
        }
        cp = (cp << 6) | (static_cast<uint8_t>(s[pos++]) & 0x3F);
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0xFFFD;
    return cp;
}

bool is_cjk_ideograph(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF01 && cp <= 0xFF60) ||
           (cp >= 0x20000 && cp <= 0x2FA1F);
}

bool is_line_start_prohibited(uint32_t cp) {
    switch (cp) {
        case 0x3001: case 0x3002: case 0x3009: case 0x300B: case 0x300D:
        case 0x300F: case 0x3011: case 0x3015: case 0x3017: case 0x3019:
        case 0x301B: case 0xFF01: case 0xFF09: case 0xFF0C: case 0xFF0E:
        case 0xFF1A: case 0xFF1B: case 0xFF1F: case 0xFF3D: case 0xFF5D:
        case 0x30FB:
            return true;
        default:
            return false;
    }
}

FontMetrics BuiltinTextMeasurer::metrics(const style::ComputedStyle& style) const {
    // Matched to DejaVu Sans OS/2 + hhea proportions (2048 upem: 1901/-483/0).
    const double fs = style.font_size;
    return FontMetrics{fs * (1901.0 / 2048.0), fs * (483.0 / 2048.0), 0.0, fs * 0.54};
}

double BuiltinTextMeasurer::codepoint_advance(uint32_t cp, double font_size, bool monospace) {
    if (cp == '\t') return font_size * (monospace ? 0.6 * 4.0 : 0.3 * 4.0);
    if (monospace) {
        return is_cjk_ideograph(cp) ? font_size * 1.2 : font_size * 0.6;
    }
    if (cp == ' ') return font_size * 0.318;
    if (cp < 0x80) {
        // Narrow punctuation & lowercase vs uppercase/digits approximations.
        if (cp == 'i' || cp == 'l' || cp == 'I' || cp == '.' || cp == ',' || cp == ':' ||
            cp == ';' || cp == '!' || cp == '|' || cp == '\'' || cp == '(' || cp == ')' ||
            cp == '[' || cp == ']') {
            return font_size * 0.32;
        }
        if (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W' || cp == '@' || cp == '%') {
            return font_size * 0.86;
        }
        if (cp >= 'A' && cp <= 'Z') return font_size * 0.70;
        return font_size * 0.60;
    }
    if (is_cjk_ideograph(cp)) return font_size * 1.0;
    if (cp >= 0x2000 && cp <= 0x206F) return font_size * 0.5;
    return font_size * 0.62;
}

double BuiltinTextMeasurer::measure(std::string_view utf8, const style::ComputedStyle& style) const {
    bool mono = false;
    for (const auto& f : style.font_families) {
        if (f.find("Mono") != std::string::npos || f == "monospace") mono = true;
    }
    double w = 0.0;
    size_t pos = 0;
    while (pos < utf8.size()) {
        w += codepoint_advance(next_codepoint(utf8, pos), style.font_size, mono);
    }
    return w;
}

size_t BuiltinTextMeasurer::fit_prefix(std::string_view utf8, double max_width,
                                       const style::ComputedStyle& style) const {
    bool mono = false;
    for (const auto& f : style.font_families) {
        if (f.find("Mono") != std::string::npos || f == "monospace") mono = true;
    }
    double w = 0.0;
    size_t pos = 0;
    size_t last = 0;
    while (pos < utf8.size()) {
        const uint32_t cp = next_codepoint(utf8, pos);
        w += codepoint_advance(cp, style.font_size, mono);
        if (w > max_width && last > 0) return last;
        last = pos;
    }
    return last == 0 ? pos : last;
}

}  // namespace toy::layout

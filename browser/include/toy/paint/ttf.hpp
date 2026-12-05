// Phase 6 — Hand-written TrueType font parser, shaper (cmap + hmtx + kern) and
// quadratic outline rasterizer with glyph bitmap caching. Zero external libraries.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "toy/layout/text_measurer.hpp"
#include "toy/paint/canvas.hpp"

namespace toy::paint {

// Flattened glyph outline in font units (Y up). Curves are already flattened into
// line segments; fill with non-zero winding rule (TrueType contour convention).
struct FontOutline {
    std::vector<Point> edges;  // pairs of points (x0,y0),(x1,y1) in font units, Y up
    double x_min = 0, y_min = 0, x_max = 0, y_max = 0;
    bool empty() const { return edges.empty(); }
};

class TrueTypeFont {
public:
    TrueTypeFont() = default;

    static std::shared_ptr<TrueTypeFont> load_from_file(const std::string& path);
    static std::vector<std::shared_ptr<TrueTypeFont>> load_faces_from_file(const std::string& path);
    static std::shared_ptr<TrueTypeFont> load_from_memory(std::vector<uint8_t> bytes,
                                                          const std::string& debug_name = "");
    // Loads every TrueType-outlined face in a .ttf (1 face) or .ttc collection (N faces)
    // while sharing a single copy of the file bytes across faces.
    static std::vector<std::shared_ptr<TrueTypeFont>> load_faces_from_memory(
        std::vector<uint8_t> bytes, const std::string& debug_name = "");

    bool valid() const { return valid_; }
    const std::string& name() const { return name_; }
    // File stem (+ "#faceIndex" for collections), kept separate from the OpenType family name
    // so filename words like "sans"/"regular" never pollute generic family classification.
    const std::string& file_alias() const { return file_alias_; }
    uint16_t units_per_em() const { return units_per_em_; }
    bool is_bold() const { return bold_; }
    bool is_italic() const { return italic_; }
    bool is_monospace() const { return monospace_; }

    // Raw font metrics in px at `font_size` (hhea ascent/descent/lineGap, OS/2 xHeight).
    layout::FontMetrics metrics_px(double font_size) const;
    // CSS Text 3 underline position (below baseline, negative => below) & thickness.
    double underline_offset_px(double font_size) const;
    double underline_thickness_px(double font_size) const;

    // Maps Unicode scalar value to glyph ID (0 = .notdef) via cmap format 12 or 4
    // (O(1) table for ASCII < 128, binary search above).
    uint16_t glyph_index(uint32_t codepoint) const;
    double advance_px(uint16_t glyph_id, double font_size) const;
    // Horizontal kerning adjustment (kern table format 0) in px, <= 0 usually.
    double kerning_px(uint16_t left_gid, uint16_t right_gid, double font_size) const;

    // Integer font-unit hot paths so shaping loops hoist `scale_for(font_size)` once
    // while preserving exact left-to-right double accumulation order.
    double scale_for(double font_size) const noexcept {
        return font_size / static_cast<double>(units_per_em_);
    }
    int advance_units(uint16_t glyph_id) const noexcept;
    int kerning_units(uint16_t left_gid, uint16_t right_gid) const noexcept;

    FontOutline glyph_outline(uint16_t glyph_id) const;

private:
    bool parse(size_t directory_offset = 0);

    std::shared_ptr<const std::vector<uint8_t>> data_;
    std::string name_;
    std::string file_alias_;
    bool valid_ = false;
    bool bold_ = false;
    bool italic_ = false;
    bool monospace_ = false;

    uint16_t units_per_em_ = 1000;
    uint16_t num_glyphs_ = 0;
    uint16_t num_hmetrics_ = 0;
    bool loca_long_ = false;
    int16_t ascent_ = 800, descent_ = -200, line_gap_ = 0;
    int16_t x_height_ = 500;
    int16_t underline_pos_ = -100;
    uint16_t underline_thick_ = 50;

    uint32_t cmap_sub_ = 0;
    uint16_t cmap_format_ = 0;
    uint32_t loca_off_ = 0;
    uint32_t glyf_off_ = 0;
    uint32_t glyf_len_ = 0;
    uint32_t hmtx_off_ = 0;
    uint32_t kern_pairs_off_ = 0;
    uint16_t kern_npairs_ = 0;

    // Phase 10.2 load-time caches (built once in parse()).
    std::array<uint16_t, 128> ascii_gid_{};
    std::vector<uint16_t> advances_;  // num_glyphs_ entries (hmtx repeated tail expanded)
    struct KernSlot {
        uint32_t key_plus1 = 0;  // ((left << 16) | right) + 1; 0 = empty
        int16_t value = 0;
    };
    std::vector<KernSlot> kern_slots_;  // power-of-two open addressing, load factor <= 0.5
    bool cache_ready_ = false;
};

struct FontFace {
    std::shared_ptr<TrueTypeFont> font;
    bool synthetic_italic = false;
    bool synthetic_bold = false;
};

class FontManager {
public:
    FontManager();
    explicit FontManager(std::vector<std::string> font_dirs);

    void add_font_dir(std::string dir);
    size_t loaded_font_count() const;

    // CSS Fonts 4 §5.2 simplified matching across loaded faces (sans/serif/mono,
    // bold threshold >= 600, italic -> oblique face or synthetic shear).
    FontFace select(const style::ComputedStyle& style) const;
    FontFace select(const std::vector<std::string>& families, int font_weight,
                    style::FontStyle font_style) const;
    // Per-script fallback: if primary face lacks a codepoint (e.g. CJK), look for
    // any loaded face that covers it. `out_gid` avoids a duplicate cmap lookup.
    FontFace select_for_codepoint(const FontFace& primary, uint32_t cp,
                                  uint16_t* out_gid = nullptr) const;

private:
    void load_directory(const std::string& dir);
    struct FaceMeta {
        std::string lower_name;
        std::string family;
        std::string norm_name;     // alphanumeric-only lowercase (for named family matching)
        std::string norm_alias;    // normalized filename stem (secondary alias only)
        bool script_fallback = false;  // CJK / emoji / symbol fallback face
    };
    void ensure_meta() const;

    std::vector<std::shared_ptr<TrueTypeFont>> faces_;
    mutable std::vector<FaceMeta> meta_;
    struct SelectSlot {
        uint64_t hash = 0;  // 0 = empty
        size_t face_count = 0;
        FontFace face;
    };
    mutable std::array<SelectSlot, 64> select_cache_{};
};

struct GlyphKey {
    const TrueTypeFont* font = nullptr;
    uint16_t gid = 0;
    uint32_t size_quarter_px = 0;  // font_size * 4 quantized
    bool italic = false;
    bool bold = false;
    bool operator==(const GlyphKey&) const = default;
};

struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const noexcept;
};

struct GlyphBitmap {
    int left = 0;   // offset from pen X (floor of outline xmin)
    int top = 0;    // offset from baseline Y (negative above baseline)
    int width = 0;
    int height = 0;
    std::vector<uint8_t> coverage;  // width*height
};

class GlyphCache {
public:
    const GlyphBitmap& get(const FontFace& face, uint16_t gid, double font_size);
    size_t size() const { return cache_.size(); }
    void clear() {
        cache_.clear();
        for (auto& e : l1_) e = {};
    }

private:
    GlyphBitmap rasterize(const FontFace& face, uint16_t gid, double font_size) const;
    // Direct-mapped L1 over stable unordered_map node addresses: repeated ASCII glyphs at a
    // fixed size hit with one tag compare instead of hashing + bucket walking per glyph.
    struct L1Entry {
        GlyphKey key{};
        const GlyphBitmap* bitmap = nullptr;
    };
    std::array<L1Entry, 1024> l1_{};
    std::unordered_map<GlyphKey, GlyphBitmap, GlyphKeyHash> cache_;
};

// Drop-in TextMeasurer backed by TrueType hmtx + kern advances. If a requested
// family is unavailable in the system font dirs, falls back to any loaded face
// (and to BuiltinTextMeasurer metrics if zero TTF files exist on the machine).
class TrueTypeTextMeasurer final : public layout::TextMeasurer {
public:
    explicit TrueTypeTextMeasurer(std::shared_ptr<FontManager> fonts = std::make_shared<FontManager>())
        : fonts_(std::move(fonts)) {}

    FontManager& fonts() { return *fonts_; }
    const FontManager& fonts() const { return *fonts_; }

    layout::FontMetrics metrics(const style::ComputedStyle& style) const override;
    double measure(std::string_view utf8, const style::ComputedStyle& style) const override;
    size_t fit_prefix(std::string_view utf8, double max_width,
                      const style::ComputedStyle& style) const override;

private:
    std::shared_ptr<FontManager> fonts_;
};

}  // namespace toy::paint

// Phase 6 — Retained Display List (CSS 2.2 Appendix E painting order) & executor.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "toy/layout/layout_tree.hpp"
#include "toy/paint/canvas.hpp"
#include "toy/paint/ttf.hpp"

namespace toy::paint {

enum class PaintOp : uint8_t {
    kFillRect,
    kDrawBorder,
    kDrawLine,         // text-decoration / horizontal rule (x..right at y)
    kDrawText,         // UTF-8 glyph run with pen origin = (rect.x, text_baseline)
    kDrawReplaced,     // replaced-element placeholder (<img> etc.)
    kPushClip,
    kPopClip,
    kBeginOpacity,     // offscreen isolated group (CSS Compositing)
    kEndOpacity,
};

// Self-contained text styling needed by the rasterizer (no dangling StyleTree refs).
// `font_families` is shared immutable so non-text DisplayItems pay zero heap allocations
// and text items share the DisplayListBuilder's interned family list instead of deep-copying
// vector<string> per item.
struct TextPaintStyle {
    double font_size = 16.0;
    std::shared_ptr<const std::vector<std::string>> font_families;
    int font_weight = 400;
    style::FontStyle font_style = style::FontStyle::kNormal;

    const std::vector<std::string>& families() const noexcept {
        static const std::vector<std::string> kDefaultFamilies{"sans-serif"};
        return font_families ? *font_families : kDefaultFamilies;
    }
    static TextPaintStyle from(const style::ComputedStyle& st);
    style::ComputedStyle to_computed_style() const;
};

struct DisplayItem {
    PaintOp op = PaintOp::kFillRect;
    layout::Rect rect{};
    layout::EdgeSizes widths{};
    style::Edges<style::BorderStyle> border_styles{};
    style::Edges<css::Color> border_colors{};
    css::Color color{};
    double opacity = 1.0;
    double thickness = 1.0;
    double baseline = 0.0;   // absolute device Y of text/decoration baseline
    std::string text;
    TextPaintStyle font;
    layout::LayoutBoxId source_box = layout::kNullBox;
};

struct PaintOptions {
    css::Color canvas_background = css::Color{255, 255, 255, 255};
    bool draw_debug_boxes = false;
};

class DisplayList {
public:
    std::vector<DisplayItem> items;
    int width = 0;
    int height = 0;
    css::Color canvas_color = css::Color{255, 255, 255, 255};

    void push(DisplayItem&& item) { items.push_back(std::move(item)); }
    void push(const DisplayItem& item) { items.push_back(item); }
    std::string to_debug_string() const;
};

// CSS 2.2 Appendix E (non-positioned, float-free subset):
//   root background propagation -> block bg -> block border -> in-flow block
//   descendants -> line boxes (inline bgs/borders -> underlines -> overlines ->
//   glyphs & atomic inlines -> line-throughs) -> list markers.
// `visibility: hidden` suppresses a box's own painting while still allowing
// explicitly `visibility: visible` descendants to paint.
DisplayList build_display_list(const layout::LayoutTree& tree, int viewport_width,
                               int viewport_height, const PaintOptions& opts = {});
// Capacity-reusing variant: clears `out.items` in place (retaining its ~10-20 MB buffer
// across repaints instead of mmap/munmap per frame).
void build_display_list_into(const layout::LayoutTree& tree, int viewport_width,
                             int viewport_height, DisplayList& out, const PaintOptions& opts = {});

// Executes a display list onto `target` using TrueType glyph rasterization.
void render_display_list(const DisplayList& list, Bitmap& target, FontManager& fonts,
                         GlyphCache* cache = nullptr);

// One-shot convenience: LayoutTree -> premultiplied RGBA8 Bitmap.
Bitmap render_page(const layout::LayoutTree& tree, int viewport_width, int viewport_height,
                   FontManager& fonts, const PaintOptions& opts = {}, GlyphCache* cache = nullptr);

// Visual border box differs for non-replaced inline fragments: layout stores the
// fragment's content/line rect and keeps vertical padding/border outside line height.
layout::Rect visual_border_box(const layout::LayoutBox& box);

}  // namespace toy::paint

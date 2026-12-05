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
    // Item bounds. For kDrawText this is the line fragment box spanning
    // [pen_x .. pen_x + measured_run_advance] (as emitted from LayoutBox::border_box); both
    // viewport culling and PaintItemMeta bounds rely on it enclosing the glyph run.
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

enum PaintMetaFlags : uint8_t {
    kMetaStackOp = 1 << 0,       // clip/opacity push/pop — must always execute in order
    kMetaOriginPoly = 1 << 1,    // slanted/curved polygons (border miters, circles, img cross)
    kMetaStackPush = 1 << 2,     // stack op that opens a scope (PushClip / BeginOpacity)
};

// Structure-of-arrays per-item paint summary (40 B vs ~208 B DisplayItem). Lets damage diff
// and clipped raster culling scan one compact sequential stream without pulling 10+ MiB of
// cold DisplayItems (or chasing their strings/shared_ptrs) through cache.
// (h1, h2) is a 128-bit content fingerprint over every rendered scalar + full text bytes +
// full font-family bytes — completely independent of heap addresses and SSO reuse.
struct PaintItemMeta {
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // conservative doc-space painted bounds
    uint64_t h1 = 0, h2 = 0;                 // 128-bit content fingerprint
    uint32_t flags = 0;
};

class DisplayList {
public:
    std::vector<DisplayItem> items;
    std::vector<PaintItemMeta> meta;
    int width = 0;
    int height = 0;
    css::Color canvas_color = css::Color{255, 255, 255, 255};

    void clear() {
        items.clear();
        meta.clear();
        write_idx_ = 0;
        rebuilding_ = false;
    }
    // Starts an in-place rebuild that overwrites existing slots (reusing std::string heap
    // buffers and skipping 50k+ destructor/constructor round-trips on incremental repaints).
    void begin_rebuild(size_t reserve_items);
    void finish_rebuild();
    bool has_meta() const noexcept { return !rebuilding_ && meta.size() == items.size(); }
    void push(DisplayItem&& item) {
        const PaintItemMeta m = summarize(item);
        if (rebuilding_ && write_idx_ < items.size()) {
            meta[write_idx_] = m;
            items[write_idx_] = std::move(item);
        } else {
            meta.push_back(m);
            items.push_back(std::move(item));
        }
        ++write_idx_;
    }
    void push(const DisplayItem& item) {
        const PaintItemMeta m = summarize(item);
        if (rebuilding_ && write_idx_ < items.size()) {
            meta[write_idx_] = m;
            items[write_idx_] = item;
        } else {
            meta.push_back(m);
            items.push_back(item);
        }
        ++write_idx_;
    }
    std::string to_debug_string() const;

private:
    static PaintItemMeta summarize(const DisplayItem& item);
    size_t write_idx_ = 0;
    bool rebuilding_ = false;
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

// View transform + optional integer device-pixel damage clip for retained-frame rendering.
// `offset_y` is added to document-space Y (i.e. -scroll_y); x + (-s) is IEEE-754 identical
// to x - s used by the old DisplayList-copying scroll path.
// Integer device-pixel damaged region between two DisplayLists in target space.
// `full == true` requests a full-surface repaint; `empty()` means zero pixel changes.
struct DamageRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool full = true;
    bool empty() const { return !full && (x1 <= x0 || y1 <= y0); }
};

// Diffs previously painted `prev` against `next` and returns a conservative integer device
// clip rect whose clear + clipped full-list replay is bit-exact to a full-surface repaint.
// Polygon/circle/fractional-rect items straddling the damage boundary are folded into the
// rect so rasterize_edges_span's (edge - origin) sees identical origins to a full repaint.
DamageRect compute_display_list_damage(const DisplayList& prev, const DisplayList& next,
                                       const FontManager& fonts, int target_w, int target_h,
                                       double offset_y = 0.0);
// Shadow-metadata overload: diffs previously painted `prev_meta` against `next` without
// keeping a second full DisplayList alive. Equal item count uses exact per-index bounds;
// any count change conservatively requests a full-frame repaint.
DamageRect compute_meta_damage(const std::vector<PaintItemMeta>& prev_meta,
                               const DisplayList& next, const FontManager& fonts,
                               int target_w, int target_h, double offset_y = 0.0);

struct RenderView {
    double offset_y = 0.0;
    bool clip_to_rect = false;
    int clip_x0 = 0, clip_y0 = 0, clip_x1 = 0, clip_y1 = 0;
};

// Executes a display list onto `target` using TrueType glyph rasterization.
void render_display_list(const DisplayList& list, Bitmap& target, FontManager& fonts,
                         GlyphCache* cache = nullptr, const RenderView& view = {});

// One-shot convenience: LayoutTree -> premultiplied RGBA8 Bitmap.
Bitmap render_page(const layout::LayoutTree& tree, int viewport_width, int viewport_height,
                   FontManager& fonts, const PaintOptions& opts = {}, GlyphCache* cache = nullptr);

// Visual border box differs for non-replaced inline fragments: layout stores the
// fragment's content/line rect and keeps vertical padding/border outside line height.
layout::Rect visual_border_box(const layout::LayoutBox& box);

}  // namespace toy::paint

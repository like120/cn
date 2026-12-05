// Phase 6 — Software rasterizer (premultiplied RGBA8) & CSS border renderer.
//
// Coordinates are device pixels (1 CSS px = dpr device px; demos use dpr = 1).
// Internally pixels are PREMULTIPLIED RGBA8 so source-over compositing is exact
// and associative for stacked primitives; PNG export un-premultiplies to straight
// RGBA8 per PNG specification (color type 6).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "toy/css/value.hpp"
#include "toy/layout/layout_tree.hpp"
#include "toy/style/computed.hpp"

namespace toy::paint {

struct Point {
    double x = 0.0;
    double y = 0.0;
};

enum class WindingRule : uint8_t { kNonZero, kEvenOdd };

// Premultiplied RGBA color ready for integer source-over.
struct PremulColor {
    uint8_t r = 0, g = 0, b = 0, a = 0;
    static PremulColor from(css::Color c, double opacity = 1.0);
};

class Bitmap {
public:
    Bitmap() = default;
    Bitmap(int width, int height, css::Color clear = css::Color::transparent());

    // Resize + clear while retaining px_ capacity when shrinking/regrowing within a prior
    // frame's allocation (avoids 12+ MiB mmap/munmap + page faults on every frame).
    void reset(int width, int height, css::Color clear = css::Color::transparent());
    // Clear an integer device-pixel sub-rectangle (clipped to bitmap bounds).
    void clear_rect(int x0, int y0, int x1, int y1, css::Color clear = css::Color::transparent());

    int width() const { return width_; }
    int height() const { return height_; }
    bool empty() const { return width_ <= 0 || height_ <= 0; }

    // Raw premultiplied RGBA8 storage, row-major, 4 bytes per pixel.
    const std::vector<uint8_t>& premul_pixels() const { return px_; }
    std::vector<uint8_t>& premul_pixels() { return px_; }

    // Un-premultiplied (straight) RGBA8 bytes for PNG encoding / inspection.
    std::vector<uint8_t> to_straight_rgba() const;
    // Reuses `out`'s allocation across frames of the same size (no repeated page faults).
    void to_straight_rgba(std::vector<uint8_t>& out) const;
    css::Color sample_straight(int x, int y) const;
    PremulColor sample_premul(int x, int y) const;

private:
    int width_ = 0;
    int height_ = 0;
    std::vector<uint8_t> px_;
};

class Canvas {
public:
    explicit Canvas(Bitmap& target) : bmp_(target) {
        base_clip_ = full_rect();
        clip_ = base_clip_;
    }

    // Sets an un-poppable device clip floor (viewport damage rect / isolated group base).
    // pop_clip() on an empty stack restores base_clip_ instead of full_rect(), so even
    // malformed/crossing clip-vs-opacity streams can never paint outside the damage rect.
    void set_base_clip(layout::Rect r) {
        base_clip_ = full_rect().intersect(r);
        clip_ = base_clip_;
        clip_stack_.clear();
    }
    layout::Rect base_clip() const { return base_clip_; }

    Bitmap& bitmap() { return bmp_; }
    const Bitmap& bitmap() const { return bmp_; }

    void push_clip(layout::Rect r);
    void pop_clip();
    layout::Rect current_clip() const { return clip_; }

    void fill_rect(layout::Rect r, css::Color color, double opacity = 1.0);
    void fill_circle(double cx, double cy, double radius, css::Color color, double opacity = 1.0);
    void stroke_circle(double cx, double cy, double radius, double thickness, css::Color color,
                       double opacity = 1.0);

    // General polygon scanline filler with 4x vertical subsampling and analytic
    // horizontal coverage. Adjacent polygons sharing an edge sum to 100% coverage
    // (no double-blended miter seams on translucent borders).
    void fill_polygon(const std::vector<Point>& pts, css::Color color, double opacity = 1.0,
                      WindingRule rule = WindingRule::kNonZero);

    // Multi-polygon single-pass fill: coverages of adjacent polygons sharing an edge
    // accumulate BEFORE compositing, so translucent miter joins blend exactly once.
    void fill_polygons(const std::vector<std::vector<Point>>& polys, css::Color color,
                       double opacity = 1.0, WindingRule rule = WindingRule::kNonZero);
    // Non-owning span overload: zero per-polygon heap allocations (used by draw_border).
    void fill_polygons(std::span<const std::span<const Point>> polys, css::Color color,
                       double opacity = 1.0, WindingRule rule = WindingRule::kNonZero);

    // Rasterize a set of edges (already closed contour edges) into `coverage`
    // (row-major w*h bytes, 0..255). Used by the TrueType glyph cache.
    static void rasterize_edges(const std::vector<Point>& edges, int w, int h, double origin_x,
                                double origin_y, std::vector<uint8_t>& coverage,
                                WindingRule rule = WindingRule::kNonZero);

    // Blits an 8-bit coverage mask (glyph) tinted with `color` at integer offset.
    void blit_mask(int dst_x, int dst_y, int w, int h, const uint8_t* mask, size_t mask_stride,
                   css::Color color, double opacity = 1.0);

    // CSS Backgrounds 3 §4–§5 / CSS 2.2 §8.5: solid, dashed, dotted, double,
    // groove, ridge, inset, outset, none, hidden with diagonal miter joins.
    void draw_border(const layout::Rect& border_box, const layout::EdgeSizes& widths,
                     const style::Edges<style::BorderStyle>& styles,
                     const style::Edges<css::Color>& colors, double opacity = 1.0);

    // Horizontal rule / text-decoration line with optional dash pattern.
    void fill_line(double x0, double x1, double y, double thickness, css::Color color,
                   double opacity = 1.0);

    // Composites an offscreen premultiplied layer over this canvas with group `opacity`
    // (CSS Compositing & Blending §5: isolated group for `opacity < 1`).
    void composite_bitmap(const Bitmap& layer, double opacity);

private:
    layout::Rect full_rect() const {
        return layout::Rect{0.0, 0.0, static_cast<double>(bmp_.width()),
                            static_cast<double>(bmp_.height())};
    }
    void blend_span(int y, int x0, int x1, PremulColor c);

    Bitmap& bmp_;
    layout::Rect base_clip_;
    layout::Rect clip_;
    std::vector<layout::Rect> clip_stack_;
};

}  // namespace toy::paint

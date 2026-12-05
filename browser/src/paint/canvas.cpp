#include "toy/paint/canvas.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>

namespace toy::paint {

namespace {

inline uint8_t mul_div_255(uint32_t a, uint32_t b) {
    // Exact rounded (a * b) / 255 for a,b in [0,255].
    const uint32_t t = a * b + 128;
    return static_cast<uint8_t>((t + (t >> 8)) >> 8);
}

inline void blend_pixel(uint8_t* dst, PremulColor s) {
    if (s.a == 255) {
        dst[0] = s.r;
        dst[1] = s.g;
        dst[2] = s.b;
        dst[3] = 255;
        return;
    }
    if (s.a == 0) return;
    const uint32_t inv = 255 - s.a;
    dst[0] = static_cast<uint8_t>(s.r + mul_div_255(dst[0], inv));
    dst[1] = static_cast<uint8_t>(s.g + mul_div_255(dst[1], inv));
    dst[2] = static_cast<uint8_t>(s.b + mul_div_255(dst[2], inv));
    dst[3] = static_cast<uint8_t>(s.a + mul_div_255(dst[3], inv));
}

inline void blend_pixel_scaled(uint8_t* dst, PremulColor s, uint8_t cov) {
    if (cov == 0 || s.a == 0) return;
    if (cov == 255) {
        blend_pixel(dst, s);
        return;
    }
    PremulColor scaled{mul_div_255(s.r, cov), mul_div_255(s.g, cov), mul_div_255(s.b, cov),
                       mul_div_255(s.a, cov)};
    blend_pixel(dst, scaled);
}

css::Color shade(css::Color c, double factor) {
    auto ch = [&](uint8_t v) -> uint8_t {
        return static_cast<uint8_t>(std::clamp(std::lround(v * factor), 0L, 255L));
    };
    return css::Color{ch(c.r), ch(c.g), ch(c.b), c.a};
}

struct Crossing {
    double x;
    int dir;
};

}  // namespace

PremulColor PremulColor::from(css::Color c, double opacity) {
    const double alpha = std::clamp(opacity, 0.0, 1.0);
    const auto a = static_cast<uint8_t>(std::clamp(std::lround(c.a * alpha), 0L, 255L));
    return PremulColor{mul_div_255(c.r, a), mul_div_255(c.g, a), mul_div_255(c.b, a), a};
}

Bitmap::Bitmap(int width, int height, css::Color clear) { reset(width, height, clear); }

void Bitmap::reset(int width, int height, css::Color clear) {
    width_ = std::max(0, width);
    height_ = std::max(0, height);
    const size_t bytes = static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4;
    if (px_.capacity() < bytes) {
        std::vector<uint8_t> fresh(bytes);
        px_.swap(fresh);
    } else {
        px_.resize(bytes);
    }
    const PremulColor c = PremulColor::from(clear);
    const uint8_t pat[4] = {c.r, c.g, c.b, c.a};
    // 4-byte memcpy pattern loop: endian-independent, no aliasing UB, auto-vectorizes
    // to 16-byte SIMD stores instead of four scalar byte stores per pixel.
    for (size_t i = 0; i + 3 < px_.size(); i += 4) std::memcpy(px_.data() + i, pat, 4);
}

void Bitmap::clear_rect(int x0, int y0, int x1, int y1, css::Color clear) {
    x0 = std::clamp(x0, 0, width_);
    x1 = std::clamp(x1, 0, width_);
    y0 = std::clamp(y0, 0, height_);
    y1 = std::clamp(y1, 0, height_);
    if (x1 <= x0 || y1 <= y0) return;
    const PremulColor c = PremulColor::from(clear);
    const uint8_t pat[4] = {c.r, c.g, c.b, c.a};
    if (x0 == 0 && x1 == width_) {
        uint8_t* base = px_.data() + static_cast<size_t>(y0) * static_cast<size_t>(width_) * 4;
        const size_t n = static_cast<size_t>(y1 - y0) * static_cast<size_t>(width_) * 4;
        for (size_t i = 0; i + 3 < n; i += 4) std::memcpy(base + i, pat, 4);
        return;
    }
    const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4;
    for (int y = y0; y < y1; ++y) {
        uint8_t* row = px_.data() +
                       (static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x0)) * 4;
        for (size_t i = 0; i + 3 < row_bytes; i += 4) std::memcpy(row + i, pat, 4);
    }
}

std::vector<uint8_t> Bitmap::to_straight_rgba() const {
    std::vector<uint8_t> out;
    to_straight_rgba(out);
    return out;
}

void Bitmap::to_straight_rgba(std::vector<uint8_t>& out) const {
    if (out.size() != px_.size()) out.resize(px_.size());
    const uint8_t* src = px_.data();
    uint8_t* dst = out.data();
    const size_t npix = px_.size() / 4;
    constexpr uint64_t kAlpha64 = (std::endian::native == std::endian::little)
                                      ? 0xFF000000FF000000ULL
                                      : 0x000000FF000000FFULL;
    auto unpremul_one = [](const uint8_t* s, uint8_t* d) {
        const uint32_t a = s[3];
        d[3] = static_cast<uint8_t>(a);
        if (a == 0) {
            d[0] = d[1] = d[2] = 0;
        } else if (a == 255) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        } else {
            d[0] = static_cast<uint8_t>(std::min(255u, (s[0] * 255u + a / 2u) / a));
            d[1] = static_cast<uint8_t>(std::min(255u, (s[1] * 255u + a / 2u) / a));
            d[2] = static_cast<uint8_t>(std::min(255u, (s[2] * 255u + a / 2u) / a));
        }
    };
    size_t p = 0;
    // 8 pixels (32 bytes) at a time: fully-opaque blocks memcpy straight through; fully
    // transparent blocks emit zeros (matches `a == 0` zeroing RGB). Mixed blocks fall back
    // to the exact per-pixel unpremultiply above. Bit-identical output on every input.
    for (; p + 8 <= npix; p += 8) {
        const uint8_t* s = src + p * 4;
        uint8_t* d = dst + p * 4;
        uint64_t q0, q1, q2, q3;
        std::memcpy(&q0, s + 0, 8);
        std::memcpy(&q1, s + 8, 8);
        std::memcpy(&q2, s + 16, 8);
        std::memcpy(&q3, s + 24, 8);
        if (((q0 & q1 & q2 & q3) & kAlpha64) == kAlpha64) {
            std::memcpy(d, s, 32);
            continue;
        }
        if (((q0 | q1 | q2 | q3) & kAlpha64) == 0) {
            std::memset(d, 0, 32);
            continue;
        }
        for (int k = 0; k < 8; ++k) unpremul_one(s + k * 4, d + k * 4);
    }
    for (; p < npix; ++p) unpremul_one(src + p * 4, dst + p * 4);
}

css::Color Bitmap::sample_straight(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return css::Color::transparent();
    const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x)) * 4;
    const uint32_t a = px_[i + 3];
    if (a == 0) return css::Color::transparent();
    return css::Color{static_cast<uint8_t>(std::min(255u, (px_[i] * 255u + a / 2u) / a)),
                      static_cast<uint8_t>(std::min(255u, (px_[i + 1] * 255u + a / 2u) / a)),
                      static_cast<uint8_t>(std::min(255u, (px_[i + 2] * 255u + a / 2u) / a)),
                      static_cast<uint8_t>(a)};
}

PremulColor Bitmap::sample_premul(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return {};
    const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x)) * 4;
    return PremulColor{px_[i], px_[i + 1], px_[i + 2], px_[i + 3]};
}

void Canvas::push_clip(layout::Rect r) {
    clip_stack_.push_back(clip_);
    clip_ = clip_.intersect(r);
}

void Canvas::pop_clip() {
    if (!clip_stack_.empty()) {
        clip_ = clip_stack_.back();
        clip_stack_.pop_back();
    } else {
        clip_ = base_clip_;
    }
}

void Canvas::blend_span(int y, int x0, int x1, PremulColor c) {
    if (x1 <= x0 || c.a == 0) return;
    uint8_t* row = bmp_.premul_pixels().data() +
                   (static_cast<size_t>(y) * static_cast<size_t>(bmp_.width()) + static_cast<size_t>(x0)) * 4;
    if (c.a == 255) {
        const uint8_t pat[4] = {c.r, c.g, c.b, 255};
        const size_t n = static_cast<size_t>(x1 - x0);
        for (size_t i = 0; i < n; ++i) std::memcpy(row + i * 4, pat, 4);
    } else {
        for (int x = x0; x < x1; ++x) {
            blend_pixel(row, c);
            row += 4;
        }
    }
}

void Canvas::fill_rect(layout::Rect r, css::Color color, double opacity) {
    const PremulColor c = PremulColor::from(color, opacity);
    if (c.a == 0) return;
    const layout::Rect vis = r.intersect(clip_).intersect(full_rect());
    if (vis.is_empty()) return;
    // Pixel-snap axis-aligned rect boundaries that are integral; keep fractional AA otherwise.
    const double x0d = std::max(vis.x, clip_.x);
    const double y0d = std::max(vis.y, clip_.y);
    const double x1d = std::min(vis.right(), clip_.right());
    const double y1d = std::min(vis.bottom(), clip_.bottom());
    if (x1d <= x0d || y1d <= y0d) return;

    const bool integral = std::abs(x0d - std::round(x0d)) < 1e-6 &&
                          std::abs(x1d - std::round(x1d)) < 1e-6 &&
                          std::abs(y0d - std::round(y0d)) < 1e-6 &&
                          std::abs(y1d - std::round(y1d)) < 1e-6;
    if (integral) {
        const int x0 = static_cast<int>(std::round(x0d));
        const int x1 = static_cast<int>(std::round(x1d));
        const int y0 = static_cast<int>(std::round(y0d));
        const int y1 = static_cast<int>(std::round(y1d));
        for (int y = y0; y < y1; ++y) blend_span(y, x0, x1, c);
        return;
    }
    fill_polygon({{x0d, y0d}, {x1d, y0d}, {x1d, y1d}, {x0d, y1d}}, color, opacity);
}

namespace {

struct RasterEdge {
    double x0, y0, x1, y1;
    int dir;
    double ymin, ymax;
};

struct RasterScratch {
    std::vector<RasterEdge> es;
    std::vector<uint16_t> acc;
    std::vector<Crossing> xs;
};

// Reuses thread-local edge/crossing/accumulator capacity across all borders, circles and
// TTF glyphs on this thread. Every floating-point expression below is kept byte-for-byte
// identical to the original so 4x-subsample lround() coverage never shifts by even 1 ULP.
void rasterize_edges_span(std::span<const Point> edges, int w, int h, double origin_x,
                          double origin_y, std::vector<uint8_t>& coverage, WindingRule rule) {
    coverage.assign(static_cast<size_t>(std::max(0, w)) * static_cast<size_t>(std::max(0, h)), 0);
    if (w <= 0 || h <= 0 || edges.empty()) return;

    thread_local RasterScratch scratch;
    auto& es = scratch.es;
    es.clear();
    es.reserve(edges.size() / 2);
    for (size_t i = 0; i + 1 < edges.size(); i += 2) {
        double x0 = edges[i].x - origin_x;
        double y0 = edges[i].y - origin_y;
        double x1 = edges[i + 1].x - origin_x;
        double y1 = edges[i + 1].y - origin_y;
        if (y0 == y1) continue;
        if (y0 > y1) {
            std::swap(x0, x1);
            std::swap(y0, y1);
            es.push_back({x0, y0, x1, y1, -1, y0, y1});
        } else {
            es.push_back({x0, y0, x1, y1, +1, y0, y1});
        }
    }
    if (es.empty()) return;

    constexpr int kSubY = 4;
    auto& acc = scratch.acc;
    acc.assign(static_cast<size_t>(w), 0);  // 0..1024 (256 * 4)
    auto& xs = scratch.xs;
    xs.clear();
    xs.reserve(es.size());

    for (int y = 0; y < h; ++y) {
        std::fill(acc.begin(), acc.end(), 0);
        bool row_has_any = false;
        for (int sub = 0; sub < kSubY; ++sub) {
            const double sy = static_cast<double>(y) + (sub + 0.5) / kSubY;
            xs.clear();
            for (const auto& e : es) {
                if (sy >= e.ymin && sy < e.ymax) {
                    const double t = (sy - e.y0) / (e.y1 - e.y0);
                    xs.push_back({e.x0 + t * (e.x1 - e.x0), e.dir});
                }
            }
            if (xs.empty()) continue;
            row_has_any = true;
            std::sort(xs.begin(), xs.end(), [](const Crossing& a, const Crossing& b) { return a.x < b.x; });

            int winding = 0;
            double span_start = 0.0;
            for (const auto& c : xs) {
                const int prev = winding;
                winding = (rule == WindingRule::kNonZero) ? (winding + c.dir) : (winding ^ 1);
                const bool was_inside = prev != 0;
                const bool now_inside = winding != 0;
                if (!was_inside && now_inside) {
                    span_start = c.x;
                } else if (was_inside && !now_inside) {
                    const double xa = std::max(0.0, span_start);
                    const double xb = std::min(static_cast<double>(w), c.x);
                    if (xb <= xa) continue;
                    const int ix0 = static_cast<int>(std::floor(xa));
                    const int ix1 = static_cast<int>(std::floor(xb));
                    if (ix0 == ix1) {
                        if (ix0 >= 0 && ix0 < w) {
                            acc[static_cast<size_t>(ix0)] +=
                                static_cast<uint16_t>(std::lround((xb - xa) * 256.0));
                        }
                    } else {
                        if (ix0 >= 0 && ix0 < w) {
                            acc[static_cast<size_t>(ix0)] +=
                                static_cast<uint16_t>(std::lround((std::floor(xa) + 1.0 - xa) * 256.0));
                        }
                        const int full_begin = std::max(0, ix0 + 1);
                        const int full_end = std::min(w, ix1);
                        for (int px = full_begin; px < full_end; ++px) {
                            acc[static_cast<size_t>(px)] += 256;
                        }
                        if (ix1 >= 0 && ix1 < w && xb > std::floor(xb)) {
                            acc[static_cast<size_t>(ix1)] +=
                                static_cast<uint16_t>(std::lround((xb - std::floor(xb)) * 256.0));
                        }
                    }
                }
            }
        }
        if (!row_has_any) continue;
        uint8_t* out = coverage.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            // 1024 -> 255 scale with rounding.
            const uint32_t v = std::min(1024u, static_cast<uint32_t>(acc[static_cast<size_t>(x)]));
            out[x] = static_cast<uint8_t>(std::min(255u, (v * 255u + 512u) / 1024u));
        }
    }
}

}  // namespace

void Canvas::rasterize_edges(const std::vector<Point>& edges, int w, int h, double origin_x,
                             double origin_y, std::vector<uint8_t>& coverage, WindingRule rule) {
    rasterize_edges_span(edges, w, h, origin_x, origin_y, coverage, rule);
}

void Canvas::fill_polygon(const std::vector<Point>& pts, css::Color color, double opacity,
                          WindingRule rule) {
    if (pts.size() < 3) return;
    const std::span<const Point> one(pts.data(), pts.size());
    fill_polygons(std::span<const std::span<const Point>>(&one, 1), color, opacity, rule);
}

void Canvas::fill_polygons(const std::vector<std::vector<Point>>& polys, css::Color color,
                           double opacity, WindingRule rule) {
    std::array<std::span<const Point>, 8> inline_spans{};
    std::vector<std::span<const Point>> heap_spans;
    std::span<const Point>* out = inline_spans.data();
    if (polys.size() > inline_spans.size()) {
        heap_spans.reserve(polys.size());
        for (const auto& p : polys) heap_spans.emplace_back(p.data(), p.size());
        out = heap_spans.data();
    } else {
        for (size_t i = 0; i < polys.size(); ++i) {
            inline_spans[i] = std::span<const Point>(polys[i].data(), polys[i].size());
        }
    }
    fill_polygons(std::span<const std::span<const Point>>(out, polys.size()), color, opacity, rule);
}

void Canvas::fill_polygons(std::span<const std::span<const Point>> polys, css::Color color,
                           double opacity, WindingRule rule) {
    const PremulColor c = PremulColor::from(color, opacity);
    if (c.a == 0 || polys.empty()) return;
    const layout::Rect vis = clip_.intersect(full_rect());
    if (vis.is_empty()) return;

    double min_x = 1e30, min_y = 1e30, max_x = -1e30, max_y = -1e30;
    size_t edge_hint = 0;
    for (const auto& pts : polys) {
        if (pts.size() >= 3) edge_hint += pts.size() * 2;
    }
    thread_local std::vector<Point> edges;
    thread_local std::vector<uint8_t> cov;
    edges.clear();
    edges.reserve(edge_hint);
    for (const auto& pts : polys) {
        if (pts.size() < 3) continue;
        for (const auto& p : pts) {
            min_x = std::min(min_x, p.x);
            max_x = std::max(max_x, p.x);
            min_y = std::min(min_y, p.y);
            max_y = std::max(max_y, p.y);
        }
        for (size_t i = 0; i < pts.size(); ++i) {
            edges.push_back(pts[i]);
            edges.push_back(pts[(i + 1) % pts.size()]);
        }
    }
    if (edges.empty()) return;
    const int x0 = std::max(0, static_cast<int>(std::floor(std::max(min_x, vis.x))));
    const int y0 = std::max(0, static_cast<int>(std::floor(std::max(min_y, vis.y))));
    const int x1 = std::min(bmp_.width(), static_cast<int>(std::ceil(std::min(max_x, vis.right()))));
    const int y1 = std::min(bmp_.height(), static_cast<int>(std::ceil(std::min(max_y, vis.bottom()))));
    if (x1 <= x0 || y1 <= y0) return;

    rasterize_edges_span(edges, x1 - x0, y1 - y0, static_cast<double>(x0), static_cast<double>(y0),
                         cov, rule);
    blit_mask(x0, y0, x1 - x0, y1 - y0, cov.data(), static_cast<size_t>(x1 - x0), color, opacity);
}

void Canvas::blit_mask(int dst_x, int dst_y, int w, int h, const uint8_t* mask, size_t stride,
                       css::Color color, double opacity) {
    const PremulColor c = PremulColor::from(color, opacity);
    if (c.a == 0 || w <= 0 || h <= 0) return;
    const layout::Rect vis = clip_.intersect(full_rect());
    // Rect::intersect clamps empty overlaps to zero width/height at max(x), max(y) — which
    // may lie beyond the bitmap or at a fractional coordinate whose floor..ceil spans 1 px.
    // Reject empty clips and clamp to bitmap bounds (no-op for any non-empty visible rect).
    if (vis.is_empty()) return;
    const int cx0 = std::max(0, static_cast<int>(std::floor(vis.x)));
    const int cy0 = std::max(0, static_cast<int>(std::floor(vis.y)));
    const int cx1 = std::min(bmp_.width(), static_cast<int>(std::ceil(vis.right())));
    const int cy1 = std::min(bmp_.height(), static_cast<int>(std::ceil(vis.bottom())));

    const int x0 = std::max(dst_x, cx0);
    const int y0 = std::max(dst_y, cy0);
    const int x1 = std::min(dst_x + w, cx1);
    const int y1 = std::min(dst_y + h, cy1);
    if (x1 <= x0 || y1 <= y0) return;
    const size_t span = static_cast<size_t>(x1 - x0);
    const size_t bmp_stride = static_cast<size_t>(bmp_.width()) * 4;
    uint8_t* base = bmp_.premul_pixels().data();
    if (c.a == 255) {
        // Opaque glyph/polygon fill: full-coverage pixels store the packed pixel directly
        // (mul_div_255(v, 255) == v and blend_pixel(s.a == 255) writes {r,g,b,255} verbatim).
        const uint8_t pat[4] = {c.r, c.g, c.b, 255};
        for (int y = y0; y < y1; ++y) {
            const uint8_t* m = mask + static_cast<size_t>(y - dst_y) * stride +
                               static_cast<size_t>(x0 - dst_x);
            uint8_t* d = base + static_cast<size_t>(y) * bmp_stride + static_cast<size_t>(x0) * 4;
            for (size_t i = 0; i < span; ++i) {
                const uint8_t cov = m[i];
                if (cov == 255) std::memcpy(d + i * 4, pat, 4);
                else if (cov != 0) blend_pixel_scaled(d + i * 4, c, cov);
            }
        }
        return;
    }
    for (int y = y0; y < y1; ++y) {
        const uint8_t* m = mask + static_cast<size_t>(y - dst_y) * stride +
                           static_cast<size_t>(x0 - dst_x);
        uint8_t* d = base + static_cast<size_t>(y) * bmp_stride + static_cast<size_t>(x0) * 4;
        for (size_t i = 0; i < span; ++i) {
            if (m[i] != 0) blend_pixel_scaled(d + i * 4, c, m[i]);
        }
    }
}

void Canvas::fill_circle(double cx, double cy, double radius, css::Color color, double opacity) {
    if (radius <= 0.0) return;
    std::vector<Point> pts;
    constexpr int kSegs = 32;
    pts.reserve(kSegs);
    for (int i = 0; i < kSegs; ++i) {
        const double a = 2.0 * 3.14159265358979323846 * i / kSegs;
        pts.push_back({cx + std::cos(a) * radius, cy + std::sin(a) * radius});
    }
    fill_polygon(pts, color, opacity);
}

void Canvas::stroke_circle(double cx, double cy, double radius, double thickness, css::Color color,
                           double opacity) {
    const double ro = radius + thickness * 0.5;
    const double ri = std::max(0.0, radius - thickness * 0.5);
    if (ro <= 0.0) return;
    constexpr int kSegs = 32;
    std::vector<Point> pts;
    pts.reserve(kSegs * 2);
    for (int i = 0; i < kSegs; ++i) {
        const double a = 2.0 * 3.14159265358979323846 * i / kSegs;
        pts.push_back({cx + std::cos(a) * ro, cy + std::sin(a) * ro});
    }
    for (int i = kSegs - 1; i >= 0; --i) {
        const double a = 2.0 * 3.14159265358979323846 * i / kSegs;
        pts.push_back({cx + std::cos(a) * ri, cy + std::sin(a) * ri});
    }
    fill_polygon(pts, color, opacity, WindingRule::kEvenOdd);
}

void Canvas::fill_line(double x0, double x1, double y, double thickness, css::Color color,
                       double opacity) {
    if (x1 <= x0 || thickness <= 0.0) return;
    // Snap decoration/baseline rules to whole device pixels for crisp 1px lines.
    const double top = std::round(y - thickness * 0.5);
    fill_rect(layout::Rect{x0, top, x1 - x0, std::max(1.0, std::round(thickness))}, color, opacity);
}

void Canvas::composite_bitmap(const Bitmap& layer, double opacity) {
    if (opacity <= 0.0 || layer.width() != bmp_.width() || layer.height() != bmp_.height()) return;
    const layout::Rect vis = clip_.intersect(full_rect());
    if (vis.is_empty()) return;
    const int x0 = std::max(0, static_cast<int>(std::floor(vis.x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(vis.y)));
    const int x1 = std::min(bmp_.width(), static_cast<int>(std::ceil(vis.right())));
    const int y1 = std::min(bmp_.height(), static_cast<int>(std::ceil(vis.bottom())));
    const double a = std::clamp(opacity, 0.0, 1.0);
    const uint8_t alpha_byte = static_cast<uint8_t>(std::lround(a * 255.0));
    if (alpha_byte == 0) return;
    const auto& src = layer.premul_pixels();
    auto& dst = bmp_.premul_pixels();
    for (int y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(bmp_.width());
        for (int x = x0; x < x1; ++x) {
            const size_t i = (row + static_cast<size_t>(x)) * 4;
            PremulColor s{src[i], src[i + 1], src[i + 2], src[i + 3]};
            if (alpha_byte != 255) {
                s = PremulColor{mul_div_255(s.r, alpha_byte), mul_div_255(s.g, alpha_byte),
                                mul_div_255(s.b, alpha_byte), mul_div_255(s.a, alpha_byte)};
            }
            blend_pixel(dst.data() + i, s);
        }
    }
}

void Canvas::draw_border(const layout::Rect& box, const layout::EdgeSizes& w,
                         const style::Edges<style::BorderStyle>& st,
                         const style::Edges<css::Color>& col, double opacity) {
    using BS = style::BorderStyle;
    auto active = [](BS s, double width) {
        return width > 0.0 && s != BS::kNone && s != BS::kHidden;
    };
    if (!active(st.top, w.top) && !active(st.right, w.right) && !active(st.bottom, w.bottom) &&
        !active(st.left, w.left)) {
        return;
    }

    const double x0 = box.x, y0 = box.y;
    const double x1 = box.right(), y1 = box.bottom();
    const double ix0 = x0 + w.left, iy0 = y0 + w.top;
    const double ix1 = x1 - w.right, iy1 = y1 - w.bottom;

    // Four non-overlapping miter trapezoids (CSS Backgrounds 3 §4.3 / §5.2).
    struct Side {
        std::array<Point, 4> quad;
        double len = 0.0;
        double width = 0.0;
        BS style = BS::kNone;
        css::Color color{};
        bool dark_outer = false;  // for inset/outset shading
    };
    const std::array<Side, 4> sides{{
        Side{std::array<Point, 4>{Point{x0, y0}, Point{x1, y0}, Point{ix1, iy0}, Point{ix0, iy0}},
             x1 - x0, w.top, st.top, col.top, true},
        Side{std::array<Point, 4>{Point{x1, y0}, Point{x1, y1}, Point{ix1, iy1}, Point{ix1, iy0}},
             y1 - y0, w.right, st.right, col.right, false},
        Side{std::array<Point, 4>{Point{x1, y1}, Point{x0, y1}, Point{ix0, iy1}, Point{ix1, iy1}},
             x1 - x0, w.bottom, st.bottom, col.bottom, false},
        Side{std::array<Point, 4>{Point{x0, y1}, Point{x0, y0}, Point{ix0, iy0}, Point{ix0, iy1}},
             y1 - y0, w.left, st.left, col.left, true},
    }};

    // Batch same-color trapezoids so shared miter edges accumulate coverage in a
    // single rasterization pass instead of compositing translucent seams twice.
    // Flat point arena + [offset,count] ranges per color batch (max 4 sides * 2 groove
    // shades = 8 distinct colors): zero heap allocations in steady state. Independent
    // from fill_polygons' scratch so dotted fill_circle() inside the loop is reentrant.
    struct BatchBuf {
        css::Color color{};
        std::vector<Point> pts;
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        std::vector<std::span<const Point>> spans;
    };
    struct BorderScratch {
        std::array<BatchBuf, 8> batches;
        size_t used = 0;
    };
    thread_local BorderScratch bs;
    bs.used = 0;
    for (auto& b : bs.batches) { b.pts.clear(); b.ranges.clear(); }

    auto flush_batch = [&](BatchBuf& b) {
        if (b.ranges.empty()) return;
        b.spans.clear();
        b.spans.reserve(b.ranges.size());
        for (const auto& [off, len] : b.ranges) {
            b.spans.emplace_back(b.pts.data() + off, len);
        }
        fill_polygons(std::span<const std::span<const Point>>(b.spans.data(), b.spans.size()),
                      b.color, opacity);
        b.pts.clear();
        b.ranges.clear();
    };
    auto add_poly = [&](css::Color color, const std::array<Point, 4>& poly) {
        if (color.a == 0) return;
        for (size_t i = 0; i < bs.used; ++i) {
            auto& b = bs.batches[i];
            if (b.color == color) {
                const auto off = static_cast<uint32_t>(b.pts.size());
                b.pts.insert(b.pts.end(), poly.begin(), poly.end());
                b.ranges.emplace_back(off, 4);
                return;
            }
        }
        if (bs.used == bs.batches.size()) {
            flush_batch(bs.batches[0]);  // unreachable for 4 sides, kept as safety valve
        } else {
            ++bs.used;
        }
        auto& b = bs.batches[bs.used - 1];
        b.color = color;
        b.pts.insert(b.pts.end(), poly.begin(), poly.end());
        b.ranges.emplace_back(0, 4);
    };

    for (const auto& s : sides) {
        if (!active(s.style, s.width) || s.len <= 0.0) continue;
        switch (s.style) {
            case BS::kSolid:
                add_poly(s.color, s.quad);
                break;
            case BS::kInset:
                add_poly(s.dark_outer ? shade(s.color, 0.62) : s.color, s.quad);
                break;
            case BS::kOutset:
                add_poly(s.dark_outer ? s.color : shade(s.color, 0.62), s.quad);
                break;
            case BS::kGroove:
            case BS::kRidge: {
                const Point m01{(s.quad[0].x + s.quad[3].x) * 0.5, (s.quad[0].y + s.quad[3].y) * 0.5};
                const Point m12{(s.quad[1].x + s.quad[2].x) * 0.5, (s.quad[1].y + s.quad[2].y) * 0.5};
                const css::Color dark = shade(s.color, 0.62);
                const css::Color light = s.color;
                const bool outer_dark = (s.style == BS::kGroove) ? s.dark_outer : !s.dark_outer;
                add_poly(outer_dark ? dark : light, {s.quad[0], s.quad[1], m12, m01});
                add_poly(outer_dark ? light : dark, {m01, m12, s.quad[2], s.quad[3]});
                break;
            }
            case BS::kDouble: {
                if (s.width < 3.0) {
                    add_poly(s.color, s.quad);
                    break;
                }
                // CSS Backgrounds 3 §4.3: two equal bands of 1/3 width, gap = remainder.
                // Parameterize every vertex from the OUTER edge toward the INNER edge.
                const double f = 1.0 / 3.0;
                auto band_quad = [&](double t_outer, double t_inner) -> std::array<Point, 4> {
                    const auto& q = s.quad;
                    auto lerp = [](Point a, Point b, double t) -> Point {
                        return Point{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
                    };
                    return {lerp(q[0], q[3], t_outer), lerp(q[1], q[2], t_outer),
                            lerp(q[1], q[2], t_inner), lerp(q[0], q[3], t_inner)};
                };
                add_poly(s.color, band_quad(0.0, f));
                add_poly(s.color, band_quad(1.0 - f, 1.0));
                break;
            }
            case BS::kDashed:
            case BS::kDotted: {
                const Point a = s.quad[0], b = s.quad[1];
                const Point ai = s.quad[3], bi = s.quad[2];
                const double dash = (s.style == BS::kDotted) ? std::max(1.0, s.width) : 3.0 * s.width;
                const double gap = (s.style == BS::kDotted) ? std::max(1.0, s.width) : 2.0 * s.width;
                const int count = std::max(1, static_cast<int>(std::round((s.len + gap) / (dash + gap))));
                const double actual_dash = std::max(0.0, (s.len - (count - 1) * gap) / count);
                for (int i = 0; i < count; ++i) {
                    const double t0 = (i * (actual_dash + gap)) / s.len;
                    const double t1 = std::min(1.0, (i * (actual_dash + gap) + actual_dash) / s.len);
                    if (t1 <= t0) continue;
                    auto lerp = [](Point p, Point q, double t) -> Point {
                        return Point{p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t};
                    };
                    if (s.style == BS::kDotted && s.width >= 2.5) {
                        const double tm = (t0 + t1) * 0.5;
                        const Point mid = lerp(lerp(a, b, tm), lerp(ai, bi, tm), 0.5);
                        fill_circle(mid.x, mid.y, s.width * 0.5, s.color, opacity);
                    } else {
                        add_poly(s.color, {lerp(a, b, t0), lerp(a, b, t1), lerp(ai, bi, t1),
                                           lerp(ai, bi, t0)});
                    }
                }
                break;
            }
            case BS::kNone:
            case BS::kHidden:
                break;
        }
    }
    for (size_t i = 0; i < bs.used; ++i) flush_batch(bs.batches[i]);
}

}  // namespace toy::paint

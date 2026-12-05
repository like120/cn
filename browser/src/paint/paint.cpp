#include "toy/paint/paint.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "toy/paint/png.hpp"

namespace toy::paint {

namespace {

using layout::BoxType;
using layout::LayoutBox;
using layout::LayoutBoxId;
using layout::Rect;
using style::BorderStyle;

const char* op_name(PaintOp op) {
    switch (op) {
        case PaintOp::kFillRect: return "FillRect";
        case PaintOp::kDrawBorder: return "DrawBorder";
        case PaintOp::kDrawLine: return "DrawLine";
        case PaintOp::kDrawText: return "DrawText";
        case PaintOp::kDrawReplaced: return "DrawReplaced";
        case PaintOp::kPushClip: return "PushClip";
        case PaintOp::kPopClip: return "PopClip";
        case PaintOp::kBeginOpacity: return "BeginOpacity";
        case PaintOp::kEndOpacity: return "EndOpacity";
    }
    return "?";
}

struct DecoSpan {
    double x0 = 0.0, x1 = 0.0;
    double baseline_y = 0.0;
    double font_size = 16.0;
    css::Color color{};
    uint8_t mask = 0;
    layout::LayoutBoxId source_box = layout::kNullBox;
};

struct IntBox {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
};

// Exact SSE2 trunc-toward-zero + correction for floor/ceil to int32 (|v| < 2^31), avoiding
// libm floor/ceil/round PLT calls on baseline x86-64 (no -msse4.1 roundsd).
inline int32_t fast_floor_i32(double v) {
    if (!(v > -2147483000.0 && v < 2147483000.0)) return v <= 0.0 ? INT32_MIN / 2 : INT32_MAX / 2;
    const int32_t t = static_cast<int32_t>(v);
    return t - (v < static_cast<double>(t) ? 1 : 0);
}
inline int32_t fast_ceil_i32(double v) {
    if (!(v > -2147483000.0 && v < 2147483000.0)) return v <= 0.0 ? INT32_MIN / 2 : INT32_MAX / 2;
    const int32_t t = static_cast<int32_t>(v);
    return t + (v > static_cast<double>(t) ? 1 : 0);
}
inline bool near_integral(double v) { return std::abs(v - std::round(v)) < 1e-6; }

IntBox shift_meta_box(const PaintItemMeta& m, double dy, bool frac_y, int64_t dy_int,
                      int tw, int th) {
    if (m.x1 <= m.x0 || m.y1 <= m.y0 || tw <= 0 || th <= 0) return {};
    IntBox out;
    out.x0 = m.x0 > 0 ? m.x0 : 0;
    out.x1 = m.x1 < tw ? m.x1 : tw;
    if (!frac_y) {
        const int64_t y0 = static_cast<int64_t>(m.y0) + dy_int;
        const int64_t y1 = static_cast<int64_t>(m.y1) + dy_int;
        out.y0 = y0 > 0 ? (y0 < th ? static_cast<int>(y0) : th) : 0;
        out.y1 = y1 > 0 ? (y1 < th ? static_cast<int>(y1) : th) : 0;
    } else {
        const int32_t y0 = fast_floor_i32(static_cast<double>(m.y0) + dy);
        const int32_t y1 = fast_ceil_i32(static_cast<double>(m.y1) + dy);
        out.y0 = y0 > 0 ? (y0 < th ? y0 : th) : 0;
        out.y1 = y1 > 0 ? (y1 < th ? y1 : th) : 0;
    }
    if (out.x1 <= out.x0 || out.y1 <= out.y0) return {};
    return out;
}

class DisplayListBuilder {
public:
    DisplayListBuilder(const layout::LayoutTree& tree, int vw, int vh, DisplayList& out,
                       const PaintOptions& opts)
        : tree_(tree), opts_(opts), list_(out) {
        list_.width = vw;
        list_.height = vh;
        list_.canvas_color = opts.canvas_background;
    }

    void run() {
        // At most ~1 paint item per laid-out fragment on typical pages (large: 52.7k items
        // for 106k boxes); avoids reserving 2x (~39 MB) for a half-full item array.
        list_.begin_rebuild(tree_.boxes().size());
        const LayoutBoxId root = tree_.root();
        if (!root) {
            list_.finish_rebuild();
            return;
        }

        // CSS Backgrounds 3 §2.11.2: propagate <html> (or <body> if html is transparent)
        // background to the canvas; suppress double-painting on the donating box.
        css::Color root_bg = tree_.style_of(root).background_color;
        if (root_bg.a == 0) {
            const auto& doc = tree_.styles().document();
            for (const auto& sn : tree_.styles().nodes()) {
                if (sn.is_text || sn.dom_node.is_null()) continue;
                if (doc.tag_name(sn.dom_node) == "body") {
                    body_sn_ = sn.id;
                    if (sn.style.background_color.a > 0) {
                        list_.canvas_color = sn.style.background_color;
                        body_donated_ = true;
                    }
                    break;
                }
            }
        } else {
            list_.canvas_color = root_bg;
            root_donated_ = true;
        }

        // Clip root content to the canvas viewport.
        DisplayItem clip;
        clip.op = PaintOp::kPushClip;
        clip.rect = Rect{0, 0, static_cast<double>(list_.width), static_cast<double>(list_.height)};
        list_.push(clip);
        emit_box(root, root_donated_);
        clip.op = PaintOp::kPopClip;
        list_.push(clip);
    }

private:
    bool is_self_visible(const LayoutBox& b) const {
        if (b.style_node == style::kNullStyleNode) return true;
        return tree_.style_of(b.id).visibility != style::Visibility::kHidden;
    }

    void emit_background_and_border(const LayoutBox& b, bool skip_bg) {
        const bool visible = is_self_visible(b);
        if (!visible) return;
        const auto& st = tree_.style_of(b.id);
        const Rect vbb = visual_border_box(b);
        if (!skip_bg && st.background_color.a > 0 && !vbb.is_empty()) {
            DisplayItem it;
            it.op = PaintOp::kFillRect;
            it.rect = vbb;
            it.color = st.background_color;
            it.source_box = b.id;
            list_.push(std::move(it));
        }
        const style::Edges<BorderStyle> bs{st.border_style.top, st.border_style.right,
                                           st.border_style.bottom, st.border_style.left};
        const style::Edges<css::Color> bc{st.border_color.top, st.border_color.right,
                                          st.border_color.bottom, st.border_color.left};
        if ((b.border.top > 0 && bs.top != BorderStyle::kNone && bs.top != BorderStyle::kHidden) ||
            (b.border.right > 0 && bs.right != BorderStyle::kNone && bs.right != BorderStyle::kHidden) ||
            (b.border.bottom > 0 && bs.bottom != BorderStyle::kNone && bs.bottom != BorderStyle::kHidden) ||
            (b.border.left > 0 && bs.left != BorderStyle::kNone && bs.left != BorderStyle::kHidden)) {
            DisplayItem it;
            it.op = PaintOp::kDrawBorder;
            it.rect = vbb;
            it.widths = b.border;
            it.border_styles = bs;
            it.border_colors = bc;
            it.source_box = b.id;
            list_.push(std::move(it));
        }
    }

    // Handles opacity isolation for principal element boxes (never anonymous/line boxes).
    template <typename Fn>
    void with_opacity(const LayoutBox& b, Fn&& fn) {
        double op = 1.0;
        if (b.style_node != style::kNullStyleNode) {
            op = std::clamp(tree_.style_of(b.id).opacity, 0.0, 1.0);
        }
        if (op <= 0.0) return;
        if (op < 1.0) {
            DisplayItem begin;
            begin.op = PaintOp::kBeginOpacity;
            begin.opacity = op;
            begin.rect = visual_border_box(b);
            begin.source_box = b.id;
            list_.push(begin);
            fn();
            DisplayItem end;
            end.op = PaintOp::kEndOpacity;
            end.source_box = b.id;
            list_.push(end);
        } else {
            fn();
        }
    }

    void emit_box(LayoutBoxId id, bool skip_bg = false) {
        const LayoutBox& b = tree_[id];
        switch (b.type) {
            case BoxType::kBlock:
            case BoxType::kInlineBlock:
                with_opacity(b, [&] { emit_block_principal(id, skip_bg); });
                break;
            case BoxType::kAnonymousBlock:
                emit_block_principal(id, true);
                break;
            case BoxType::kLineBox:
                emit_line_box(id);
                break;
            case BoxType::kListMarker:
                emit_marker(id);
                break;
            case BoxType::kText:
                emit_text(id);
                break;
            case BoxType::kInline:
            case BoxType::kLineBreak:
                break;
        }
    }

    void emit_block_principal(LayoutBoxId id, bool skip_bg) {
        const LayoutBox& b = tree_[id];
        if (b.style_node != style::kNullStyleNode) {
            skip_bg = skip_bg || (body_donated_ && b.style_node == body_sn_);
        }
        emit_background_and_border(b, skip_bg);

        if ((b.tag == "img" || b.tag == "video" || b.tag == "canvas") &&
            b.type == BoxType::kInlineBlock && is_self_visible(b)) {
            DisplayItem it;
            it.op = PaintOp::kDrawReplaced;
            it.rect = b.content_box();
            it.color = tree_.style_of(id).color;
            it.source_box = id;
            list_.push(std::move(it));
        }

        // Step 4 (Appendix E): in-flow non-positioned block-level descendants, in tree order.
        for (LayoutBoxId c : b.children) {
            const BoxType t = tree_[c].type;
            if (t == BoxType::kBlock || t == BoxType::kAnonymousBlock) emit_box(c);
        }
        // Step 7: line boxes belonging directly to this IFC root.
        for (LayoutBoxId c : b.children) {
            if (tree_[c].type == BoxType::kLineBox) emit_line_box(c);
        }
        // Principal list-item marker box.
        for (LayoutBoxId c : b.children) {
            if (tree_[c].type == BoxType::kListMarker) emit_marker(c);
        }
        if (opts_.draw_debug_boxes && is_self_visible(b)) {
            DisplayItem it;
            it.op = PaintOp::kDrawBorder;
            it.rect = b.border_box;
            it.widths = layout::EdgeSizes{1, 1, 1, 1};
            it.border_styles = {BorderStyle::kDashed, BorderStyle::kDashed, BorderStyle::kDashed,
                                BorderStyle::kDashed};
            const auto dbg = css::Color{255, 0, 128, 120};
            it.border_colors = {dbg, dbg, dbg, dbg};
            list_.push(std::move(it));
        }
    }

    struct DecoRun {
        bool active = false;
        bool has_span = false;
        double start_x = 0.0, end_x = 0.0;
        double baseline_y = 0.0;
        double font_size = 16.0;
        css::Color color{};
        layout::LayoutBoxId owner = layout::kNullBox;
    };

    static int deco_bit_index(uint8_t bit) {
        if (bit == style::kDecoUnderline) return 0;
        if (bit == style::kDecoOverline) return 1;
        return 2;
    }

    void flush_deco(DecoRun& r, uint8_t bit, std::vector<DecoSpan>& decos) {
        if (r.active && r.has_span && r.end_x > r.start_x) {
            decos.push_back(DecoSpan{r.start_x, r.end_x, r.baseline_y, r.font_size, r.color, bit,
                                     r.owner});
        }
        r.has_span = false;
    }

    void collect_inline_visuals(LayoutBoxId id, std::array<DecoRun, 3>& runs,
                                std::vector<DecoSpan>& decos) {
        const LayoutBox& b = tree_[id];
        static constexpr uint8_t kBits[3] = {style::kDecoUnderline, style::kDecoOverline,
                                             style::kDecoLineThrough};
        if (b.type == BoxType::kInline) {
            emit_background_and_border(b, false);
            const auto& st = tree_.style_of(id);
            std::array<bool, 3> started{};
            const Rect vbb = visual_border_box(b);
            if (is_self_visible(b)) {
                for (int k = 0; k < 3; ++k) {
                    if ((st.text_decoration & kBits[k]) && !runs[static_cast<size_t>(k)].active) {
                        auto& r = runs[static_cast<size_t>(k)];
                        r.active = true;
                        r.has_span = true;
                        r.start_x = r.end_x = vbb.x;
                        r.baseline_y = b.border_box.y + b.baseline;
                        r.font_size = st.font_size;
                        r.color = st.color;
                        r.owner = id;
                        started[static_cast<size_t>(k)] = true;
                    }
                }
            }
            for (LayoutBoxId c : b.children) collect_inline_visuals(c, runs, decos);
            for (int k = 0; k < 3; ++k) {
                if (started[static_cast<size_t>(k)]) {
                    auto& r = runs[static_cast<size_t>(k)];
                    if (r.has_span) r.end_x = std::max(r.end_x, vbb.right());
                    flush_deco(r, kBits[k], decos);
                    r.active = false;
                }
            }
            return;
        }
        if (b.type == BoxType::kText) {
            if (is_self_visible(b)) {
                for (auto& r : runs) {
                    if (!r.active) continue;
                    if (!r.has_span) {
                        r.start_x = b.border_box.x;
                        r.end_x = b.border_box.right();
                        r.has_span = true;
                    } else if (b.border_box.x <= r.end_x + 1e-6) {
                        r.end_x = std::max(r.end_x, b.border_box.right());
                    } else {
                        r.end_x = b.border_box.right();
                    }
                }
            }
            return;
        }
        if (b.type == BoxType::kInlineBlock) {
            // Atomic inline-level boxes break decoration runs (CSS Text 3 §4: images and
            // inline-blocks are never underlined by ancestor decorations).
            for (int k = 0; k < 3; ++k) flush_deco(runs[static_cast<size_t>(k)], kBits[k], decos);
            return;
        }
        for (LayoutBoxId c : b.children) collect_inline_visuals(c, runs, decos);
    }

    void emit_line_contents(LayoutBoxId id) {
        const LayoutBox& b = tree_[id];
        switch (b.type) {
            case BoxType::kInline:
                for (LayoutBoxId c : b.children) emit_line_contents(c);
                break;
            case BoxType::kText:
                emit_text(id);
                break;
            case BoxType::kInlineBlock:
                emit_box(id);
                break;
            case BoxType::kLineBox:
                emit_line_box(id);
                break;
            case BoxType::kListMarker:
                emit_marker(id);
                break;
            case BoxType::kBlock:
            case BoxType::kAnonymousBlock:
            case BoxType::kLineBreak:
                break;
        }
    }

    void emit_line_box(LayoutBoxId line_id) {
        const LayoutBox& lb = tree_[line_id];
        const auto& container_st = tree_.style_of(lb.parent ? lb.parent : line_id);
        std::vector<DecoSpan> decos;
        std::array<DecoRun, 3> runs{};
        static constexpr uint8_t kBits[3] = {style::kDecoUnderline, style::kDecoOverline,
                                             style::kDecoLineThrough};
        const LayoutBox& container = tree_[lb.parent ? lb.parent : line_id];
        for (int k = 0; k < 3; ++k) {
            if ((container_st.text_decoration & kBits[k]) &&
                container_st.visibility != style::Visibility::kHidden) {
                runs[static_cast<size_t>(k)] =
                    DecoRun{true, false, 0.0, 0.0, lb.border_box.y + lb.baseline,
                            container_st.font_size, container_st.color, container.id};
            }
        }
        for (LayoutBoxId c : lb.children) {
            collect_inline_visuals(c, runs, decos);
        }
        for (int k = 0; k < 3; ++k) flush_deco(runs[static_cast<size_t>(k)], kBits[k], decos);

        auto emit_decos = [&](uint8_t bit) {
            for (const auto& d : decos) {
                if (!(d.mask & bit) || d.x1 <= d.x0) continue;
                DisplayItem it;
                it.op = PaintOp::kDrawLine;
                it.rect = Rect{d.x0, d.baseline_y, d.x1 - d.x0, 1.0};
                it.color = d.color;
                it.baseline = d.baseline_y;
                it.font.font_size = d.font_size;
                it.source_box = d.source_box;
                // Pack decoration kind into `widths.top`: 1=underline, 2=overline, 3=through.
                it.widths.top = (bit == style::kDecoUnderline) ? 1.0
                                : (bit == style::kDecoOverline) ? 2.0
                                                                : 3.0;
                list_.push(std::move(it));
            }
        };

        // CSS 2.2 Appendix E.2: underline -> overline -> text & atomic inlines -> line-through.
        emit_decos(style::kDecoUnderline);
        emit_decos(style::kDecoOverline);
        for (LayoutBoxId c : lb.children) emit_line_contents(c);
        emit_decos(style::kDecoLineThrough);
    }

    void emit_text(LayoutBoxId id) {
        const LayoutBox& b = tree_[id];
        if (!is_self_visible(b) || b.text.empty()) return;
        const auto& st = tree_.style_of(id);
        DisplayItem it;
        it.op = PaintOp::kDrawText;
        it.rect = b.border_box;
        it.color = st.color;
        it.baseline = b.border_box.y + b.baseline;
        it.text = b.text;
        it.font = TextPaintStyle{st.font_size, st.font_families.shared(),
                                 st.font_weight, st.font_style};
        it.source_box = id;
        list_.push(std::move(it));
    }

    void emit_marker(LayoutBoxId id) {
        const LayoutBox& b = tree_[id];
        if (!is_self_visible(b) || b.text.empty()) return;
        const auto& st = tree_.style_of(id);
        if (st.list_style_type == style::ListStyleType::kDisc ||
            st.list_style_type == style::ListStyleType::kCircle ||
            st.list_style_type == style::ListStyleType::kSquare) {
            // Geometric markers guarantee crisp discs/circles/squares independent of font.
            DisplayItem it;
            it.op = PaintOp::kDrawReplaced;
            it.rect = b.border_box;
            it.color = st.color;
            it.baseline = b.border_box.y + b.baseline;
            it.font.font_size = st.font_size;
            it.widths.top = 100.0 + static_cast<double>(st.list_style_type);
            it.source_box = id;
            list_.push(std::move(it));
            return;
        }
        emit_text(id);
    }

    const layout::LayoutTree& tree_;
    const PaintOptions& opts_;
    DisplayList& list_;
    bool root_donated_ = false;
    bool body_donated_ = false;
    style::StyleNodeId body_sn_ = style::kNullStyleNode;
};

void draw_replaced(Canvas& canvas, const DisplayItem& it, double dy) {
    if (it.widths.top >= 100.0) {
        // Geometric list marker (::marker disc/circle/square) centered on baseline - 0.3em.
        const auto kind = static_cast<style::ListStyleType>(static_cast<int>(it.widths.top) - 100);
        const double size = std::max(3.0, it.font.font_size * 0.32);
        const double cx = it.rect.x + it.rect.width * 0.42;
        const double baseline = it.baseline + dy;
        const double cy = baseline - it.font.font_size * 0.32;
        switch (kind) {
            case style::ListStyleType::kDisc:
                canvas.fill_circle(cx, cy, size * 0.5, it.color, it.opacity);
                break;
            case style::ListStyleType::kCircle:
                canvas.stroke_circle(cx, cy, size * 0.5 - 0.5, 1.0, it.color, it.opacity);
                break;
            case style::ListStyleType::kSquare:
                canvas.fill_rect(Rect{cx - size * 0.5, cy - size * 0.5, size, size}, it.color, it.opacity);
                break;
            default:
                break;
        }
        return;
    }
    // Broken/unloaded replaced element (<img>): subtle box with diagonal cross.
    const Rect r{it.rect.x, it.rect.y + dy, it.rect.width, it.rect.height};
    if (r.is_empty()) return;
    canvas.fill_rect(r, css::Color{241, 245, 249, 255}, it.opacity);
    const auto line_col = css::Color{148, 163, 184, 255};
    const style::Edges<BorderStyle> bs{BorderStyle::kSolid, BorderStyle::kSolid,
                                       BorderStyle::kSolid, BorderStyle::kSolid};
    const style::Edges<css::Color> bc{line_col, line_col, line_col, line_col};
    canvas.draw_border(r, layout::EdgeSizes{1, 1, 1, 1}, bs, bc, it.opacity);
    canvas.fill_polygon({{r.x, r.y}, {r.x + 1, r.y}, {r.right(), r.bottom() - 1}, {r.right(), r.bottom()}},
                        line_col, it.opacity);
    canvas.fill_polygon({{r.right() - 1, r.y}, {r.right(), r.y}, {r.x + 1, r.bottom()}, {r.x, r.bottom()}},
                        line_col, it.opacity);
}

}  // namespace

TextPaintStyle TextPaintStyle::from(const style::ComputedStyle& st) {
    return TextPaintStyle{st.font_size, st.font_families.shared(),
                          st.font_weight, st.font_style};
}

style::ComputedStyle TextPaintStyle::to_computed_style() const {
    style::ComputedStyle st;
    st.font_size = font_size;
    st.font_families = font_families ? style::FontFamilyList(font_families)
                                     : style::FontFamilyList({"sans-serif"});
    st.font_weight = font_weight;
    st.font_style = font_style;
    return st;
}

std::string DisplayList::to_debug_string() const {
    std::string out;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "DisplayList %dx%d canvas=rgba(%u,%u,%u,%u) items=%zu\n", width,
                  height, canvas_color.r, canvas_color.g, canvas_color.b, canvas_color.a, items.size());
    out += buf;
    int depth = 0;
    for (const auto& it : items) {
        if (it.op == PaintOp::kPopClip || it.op == PaintOp::kEndOpacity) depth = std::max(0, depth - 1);
        out.append(static_cast<size_t>(depth) * 2, ' ');
        out += op_name(it.op);
        switch (it.op) {
            case PaintOp::kFillRect:
            case PaintOp::kDrawBorder:
            case PaintOp::kDrawReplaced:
            case PaintOp::kPushClip:
            case PaintOp::kBeginOpacity:
                std::snprintf(buf, sizeof(buf), " [%.2f,%.2f %.2fx%.2f] rgba(%u,%u,%u,%u)", it.rect.x,
                              it.rect.y, it.rect.width, it.rect.height, it.color.r, it.color.g,
                              it.color.b, it.color.a);
                out += buf;
                if (it.op == PaintOp::kBeginOpacity) {
                    std::snprintf(buf, sizeof(buf), " opacity=%.3f", it.opacity);
                    out += buf;
                }
                break;
            case PaintOp::kDrawLine:
                std::snprintf(buf, sizeof(buf), " kind=%d x=[%.2f..%.2f] base=%.2f rgba(%u,%u,%u,%u)",
                              static_cast<int>(it.widths.top), it.rect.x, it.rect.right(), it.baseline,
                              it.color.r, it.color.g, it.color.b, it.color.a);
                out += buf;
                break;
            case PaintOp::kDrawText: {
                std::string esc;
                for (char c : it.text) {
                    if (c == '\n') esc += "\\n";
                    else esc.push_back(c);
                }
                std::snprintf(buf, sizeof(buf),
                              " x=%.2f base=%.2f size=%.2f w=%d rgba(%u,%u,%u,%u) \"%s\"", it.rect.x,
                              it.baseline, it.font.font_size, it.font.font_weight, it.color.r,
                              it.color.g, it.color.b, it.color.a, esc.c_str());
                out += buf;
                break;
            }
            case PaintOp::kPopClip:
            case PaintOp::kEndOpacity:
                break;
        }
        out.push_back('\n');
        if (it.op == PaintOp::kPushClip || it.op == PaintOp::kBeginOpacity) ++depth;
    }
    return out;
}

layout::Rect visual_border_box(const layout::LayoutBox& box) {
    if (box.type == BoxType::kInline) {
        return Rect{box.border_box.x, box.border_box.y - box.border.top - box.padding.top,
                    box.border_box.width,
                    box.border_box.height + box.border.vertical() + box.padding.vertical()};
    }
    return box.border_box;
}

DisplayList build_display_list(const layout::LayoutTree& tree, int viewport_width,
                               int viewport_height, const PaintOptions& opts) {
    DisplayList list;
    build_display_list_into(tree, viewport_width, viewport_height, list, opts);
    return list;
}

void build_display_list_into(const layout::LayoutTree& tree, int viewport_width,
                             int viewport_height, DisplayList& out, const PaintOptions& opts) {
    DisplayListBuilder(tree, viewport_width, viewport_height, out, opts).run();
    out.finish_rebuild();
}

void render_display_list(const DisplayList& list, Bitmap& target, FontManager& fonts,
                         GlyphCache* cache, const RenderView& view) {
    GlyphCache local_cache;
    GlyphCache& glyphs = cache ? *cache : local_cache;
    const double dy = view.offset_y;

    // Use an explicit stack of {Canvas, opacity} — Canvas holds a Bitmap& so it is stable
    // as long as its Bitmap is owned by unique_ptr / target reference.
    struct CanvasEntry {
        std::unique_ptr<Canvas> canvas;
        Bitmap* owned = nullptr;  // points into layer_pool for offscreen groups
        Rect base_clip;
        double opacity = 1.0;
    };
    // Reuse offscreen opacity-group surfaces across frames/groups (thread-local pool,
    // non-reentrant: render_display_list never calls itself recursively).
    thread_local std::vector<std::unique_ptr<Bitmap>> layer_pool;
    thread_local std::vector<CanvasEntry> stack;
    stack.clear();
    stack.push_back(CanvasEntry{std::make_unique<Canvas>(target), nullptr, {}, 1.0});
    if (view.clip_to_rect) {
        stack.back().canvas->set_base_clip(
            Rect{static_cast<double>(view.clip_x0), static_cast<double>(view.clip_y0),
                 static_cast<double>(view.clip_x1 - view.clip_x0),
                 static_cast<double>(view.clip_y1 - view.clip_y0)});
    }
    stack.back().base_clip = stack.back().canvas->base_clip();

    const bool meta_cull = view.clip_to_rect && list.has_meta();
    const bool frac_dy = !near_integral(dy);
    const int64_t dy_int = frac_dy ? 0 : static_cast<int64_t>(std::llround(dy));
    const IntBox view_clip{view.clip_x0, view.clip_y0, view.clip_x1, view.clip_y1};
    for (size_t item_idx = 0; item_idx < list.items.size(); ++item_idx) {
        if (meta_cull) {
            const PaintItemMeta& m = list.meta[item_idx];
            if (!(m.flags & kMetaStackOp)) {
                const IntBox ib = shift_meta_box(m, dy, frac_dy, dy_int, target.width(), target.height());
                if (ib.empty() || ib.x1 <= view_clip.x0 || ib.x0 >= view_clip.x1 ||
                    ib.y1 <= view_clip.y0 || ib.y0 >= view_clip.y1) {
                    continue;
                }
            }
        }
        const auto& it = list.items[item_idx];
        Canvas& c = *stack.back().canvas;
        const double ry = it.rect.y + dy;
        const double rbottom = ry + it.rect.height;  // == (it.rect.y + dy) + h; see bottom() below
        const double rbase = it.baseline + dy;
        // Conservative viewport/clip culling (never cull clip/opacity stack ops).
        // Generous 1–2em margins around text baselines guarantee no glyph overhang is lost;
        // kFillRect uses zero pad (fill_rect intersects with the exact same clip rect).
        if (it.op != PaintOp::kPushClip && it.op != PaintOp::kPopClip &&
            it.op != PaintOp::kBeginOpacity && it.op != PaintOp::kEndOpacity) {
            const Rect clip = c.current_clip();
            if (it.op == PaintOp::kDrawText || it.op == PaintOp::kDrawLine) {
                const double pad = it.font.font_size > 0 ? it.font.font_size : 0.0;
                const double top = std::min(ry, rbase - 2.0 * pad);
                const double bottom = std::max(rbottom, rbase + pad);
                if (bottom < clip.y || top > clip.bottom() ||
                    it.rect.right() + pad < clip.x || it.rect.x - pad > clip.right()) {
                    continue;
                }
            } else if (rbottom < clip.y || ry > clip.bottom() ||
                       it.rect.right() < clip.x || it.rect.x > clip.right()) {
                continue;
            }
        }
        const Rect shifted_rect{it.rect.x, ry, it.rect.width, it.rect.height};
        switch (it.op) {
            case PaintOp::kFillRect:
                c.fill_rect(shifted_rect, it.color, it.opacity);
                break;
            case PaintOp::kDrawBorder:
                c.draw_border(shifted_rect, it.widths, it.border_styles, it.border_colors, it.opacity);
                break;
            case PaintOp::kDrawLine: {
                const int kind = static_cast<int>(it.widths.top);
                const FontFace face = fonts.select(it.font.families(), it.font.font_weight,
                                                   it.font.font_style);
                double thick = std::max(1.0, std::round(it.font.font_size / 14.0));
                double y = rbase;
                if (kind == 1) {
                    const double off = face.font ? face.font->underline_offset_px(it.font.font_size)
                                                 : it.font.font_size * 0.10;
                    if (face.font) thick = face.font->underline_thickness_px(it.font.font_size);
                    y = rbase + off;
                } else if (kind == 2) {
                    double asc = it.font.font_size * 0.9;
                    if (face.font) asc = face.font->metrics_px(it.font.font_size).ascent;
                    y = rbase - asc;
                } else {
                    double xh = it.font.font_size * 0.5;
                    if (face.font) xh = face.font->metrics_px(it.font.font_size).x_height;
                    y = rbase - xh * 0.55;
                }
                c.fill_line(it.rect.x, it.rect.right(), y, thick, it.color, it.opacity);
                break;
            }
            case PaintOp::kDrawReplaced:
                draw_replaced(c, it, dy);
                break;
            case PaintOp::kPushClip:
                c.push_clip(shifted_rect);
                break;
            case PaintOp::kPopClip:
                c.pop_clip();
                break;
            case PaintOp::kBeginOpacity: {
                const size_t depth = stack.size() - 1;
                if (layer_pool.size() <= depth) layer_pool.resize(depth + 1);
                if (!layer_pool[depth]) layer_pool[depth] = std::make_unique<Bitmap>();
                Bitmap* offscreen = layer_pool[depth].get();
                if (offscreen->width() != target.width() || offscreen->height() != target.height()) {
                    offscreen->reset(target.width(), target.height(), css::Color::transparent());
                } else if (view.clip_to_rect) {
                    // composite_bitmap only reads inside current clip; clearing just the
                    // damaged device rect avoids touching 12 MiB per opacity group.
                    const Rect cc = c.current_clip();
                    offscreen->clear_rect(static_cast<int>(std::floor(cc.x)),
                                          static_cast<int>(std::floor(cc.y)),
                                          static_cast<int>(std::ceil(cc.right())),
                                          static_cast<int>(std::ceil(cc.bottom())),
                                          css::Color::transparent());
                } else {
                    offscreen->clear_rect(0, 0, target.width(), target.height(),
                                          css::Color::transparent());
                }
                CanvasEntry next;
                next.canvas = std::make_unique<Canvas>(*offscreen);
                next.base_clip = c.current_clip();
                next.canvas->set_base_clip(next.base_clip);
                next.opacity = it.opacity;
                next.owned = offscreen;
                stack.push_back(std::move(next));
                break;
            }
            case PaintOp::kEndOpacity: {
                if (stack.size() > 1) {
                    CanvasEntry top = std::move(stack.back());
                    stack.pop_back();
                    // Composite strictly inside the group's base clip: identity for balanced
                    // nesting, and prevents reading uncleared pooled offscreen pixels when a
                    // malformed stream pops a pre-group clip before kEndOpacity.
                    Canvas& dst = *stack.back().canvas;
                    dst.push_clip(top.base_clip);
                    dst.composite_bitmap(*top.owned, top.opacity);
                    dst.pop_clip();
                }
                break;
            }
            case PaintOp::kDrawText: {
                const double font_size = it.font.font_size;
                const FontFace primary = fonts.select(it.font.families(), it.font.font_weight,
                                                      it.font.font_style);
                if (!primary.font) {
                    // No system fonts installed: deterministic tofu boxes so layout is inspectable.
                    double px = it.rect.x;
                    size_t pos = 0;
                    while (pos < it.text.size()) {
                        const uint32_t cp = layout::next_codepoint(it.text, pos);
                        if (cp > 0x20) {
                            const double w = it.font.font_size * 0.5;
                            c.draw_border(Rect{px, rbase - it.font.font_size * 0.75, w,
                                               it.font.font_size * 0.9},
                                          layout::EdgeSizes{1, 1, 1, 1},
                                          {BorderStyle::kSolid, BorderStyle::kSolid, BorderStyle::kSolid,
                                           BorderStyle::kSolid},
                                          {it.color, it.color, it.color, it.color}, it.opacity);
                            px += w;
                        } else {
                            px += it.font.font_size * 0.25;
                        }
                    }
                    break;
                }
                double pen_x = it.rect.x;
                const int base_y = static_cast<int>(std::lround(rbase));
                const double primary_scale = primary.font->scale_for(font_size);
                size_t pos = 0;
                const TrueTypeFont* prev_font = nullptr;
                uint16_t prev_gid = 0;
                while (pos < it.text.size()) {
                    const uint32_t cp = layout::next_codepoint(it.text, pos);
                    uint16_t gid = 0;
                    const FontFace face = fonts.select_for_codepoint(primary, cp, &gid);
                    if (!face.font) break;
                    const double scale = face.font.get() == primary.font.get()
                                             ? primary_scale
                                             : face.font->scale_for(font_size);
                    if (prev_font == face.font.get() && prev_gid != 0) {
                        pen_x += static_cast<double>(face.font->kerning_units(prev_gid, gid)) * scale;
                    }
                    // gid == 0 (.notdef) renders the font's tofu box for uncovered scripts
                    // (e.g. CJK when no CJK font is installed); U+0020 has its own empty glyph.
                    const GlyphBitmap& gb = glyphs.get(face, gid, font_size);
                    if (gb.width > 0 && gb.height > 0) {
                        const int gx = static_cast<int>(std::lround(pen_x)) + gb.left;
                        const int gy = base_y + gb.top;
                        c.blit_mask(gx, gy, gb.width, gb.height, gb.coverage.data(),
                                    static_cast<size_t>(gb.width), it.color, it.opacity);
                    }
                    pen_x += static_cast<double>(face.font->advance_units(gid)) * scale;
                    prev_font = face.font.get();
                    prev_gid = gid;
                }
                break;
            }
        }
    }
}

namespace {

IntBox union_box(IntBox a, IntBox b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return IntBox{std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1),
                  std::max(a.y1, b.y1)};
}

inline uint64_t mix_word(uint64_t h, uint64_t w) {
    h ^= w;
    h *= 0x9e3779b185ebca87ULL;
    return h ^ (h >> 29);
}

struct DualHash {
    uint64_t a = 0x9e3779b97f4a7c15ULL;
    uint64_t b = 0xbf58476d1ce4e5b9ULL;
    uint64_t tail = 0;
    uint32_t tail_n = 0;
    uint64_t total = 0;

    inline void word(uint64_t v) {
        a = mix_word(a, v);
        b = mix_word(b, v ^ 0x94d049bb133111ebULL);
        ++total;
    }
    inline void bytes(const void* p, size_t n) {
        const auto* s = static_cast<const uint8_t*>(p);
        total += n;
        size_t i = 0;
        if (tail_n) {
            while (i < n && tail_n < 8) tail |= static_cast<uint64_t>(s[i++]) << (8 * tail_n++);
            if (tail_n == 8) {
                word(tail);
                tail = 0;
                tail_n = 0;
            }
        }
        for (; i + 8 <= n; i += 8) {
            uint64_t v;
            std::memcpy(&v, s + i, 8);
            word(v);
        }
        while (i < n) tail |= static_cast<uint64_t>(s[i++]) << (8 * tail_n++);
    }
    inline void dbl(double d) {
        uint64_t v;
        std::memcpy(&v, &d, 8);
        word(v);
    }
    inline void u32(uint32_t v) { word(static_cast<uint64_t>(v)); }
    inline uint64_t finish_a() {
        if (tail_n) word(tail);
        return mix_word(a, total * 0x517cc1b727220a95ULL);
    }
    inline uint64_t finish_b() const { return b ^ (total * 0x27220a95ULL); }
};

}  // namespace

PaintItemMeta DisplayList::summarize(const DisplayItem& it) {
    PaintItemMeta m;
    const double rx = it.rect.x, ry = it.rect.y;
    const double rr = rx + it.rect.width, rb = ry + it.rect.height;
    const double base = it.baseline;
    auto set_box = [&](double x0, double y0, double x1, double y1) {
        if (x1 > x0 && y1 > y0) {
            m.x0 = fast_floor_i32(x0);
            m.y0 = fast_floor_i32(y0);
            m.x1 = fast_ceil_i32(x1);
            m.y1 = fast_ceil_i32(y1);
        }
    };
    switch (it.op) {
        case PaintOp::kFillRect:
            set_box(rx - 1.0, ry - 1.0, rr + 1.0, rb + 1.0);
            break;
        case PaintOp::kDrawBorder: {
            double wmax = it.widths.top > it.widths.right ? it.widths.top : it.widths.right;
            wmax = wmax > it.widths.bottom ? wmax : it.widths.bottom;
            wmax = wmax > it.widths.left ? wmax : it.widths.left;
            const double pad = (wmax > 0.0 ? wmax : 0.0) * 0.5 + 2.0;
            set_box(rx - pad, ry - pad, rr + pad, rb + pad);
            break;
        }
        case PaintOp::kDrawLine: {
            const double fs = it.font.font_size > 0.0 ? it.font.font_size : 0.0;
            const double t1 = ry < base - 1.5 * fs ? ry : base - 1.5 * fs;
            const double b1 = rb > base + fs ? rb : base + fs;
            set_box(rx - 2.0, t1 - 2.0, rr + 2.0, b1 + 2.0);
            break;
        }
        case PaintOp::kDrawText: {
            const double fs = it.font.font_size > 0.0 ? it.font.font_size : 0.0;
            const double pad = fs + 2.0;  // >= render_display_list's +-fs horizontal cull pad
            const double t1 = ry < base - 2.0 * fs ? ry : base - 2.0 * fs;
            const double b1 = rb > base + fs ? rb : base + fs;
            set_box(rx - pad, t1 - 2.0, rr + pad, b1 + 2.0);
            break;
        }
        case PaintOp::kDrawReplaced: {
            if (it.widths.top >= 100.0) {
                // Geometric ::marker (disc/circle/square): all vertices lie within size/2 of
                // (cx, cy) — tight bounds that provably contain the polygon's min_x/min_y.
                const double fs = it.font.font_size > 0.0 ? it.font.font_size : 0.0;
                const double half = (fs * 0.32 > 3.0 ? fs * 0.32 : 3.0) * 0.5;
                const double cx = rx + it.rect.width * 0.42;
                const double cy = base - fs * 0.32;
                set_box(cx - half - 2.0, cy - half - 2.0, cx + half + 2.0, cy + half + 2.0);
            } else {
                // Broken <img>: background rect, 1px border & two diagonal quads span r.
                set_box(rx - 2.0, ry - 2.0, rr + 2.0, rb + 2.0);
            }
            break;
        }
        case PaintOp::kPushClip:
        case PaintOp::kPopClip:
        case PaintOp::kBeginOpacity:
        case PaintOp::kEndOpacity:
            break;
    }
    DualHash h;
    h.u32(static_cast<uint32_t>(it.op));
    h.dbl(it.rect.x);
    h.dbl(it.rect.y);
    h.dbl(it.rect.width);
    h.dbl(it.rect.height);
    h.u32(static_cast<uint32_t>(it.color.r) | (static_cast<uint32_t>(it.color.g) << 8) |
          (static_cast<uint32_t>(it.color.b) << 16) | (static_cast<uint32_t>(it.color.a) << 24));
    h.dbl(it.opacity);
    // families() is either an immutable shared_ptr<const Vec> or a process-lifetime static;
    // mixing its address is 1 word instead of ~29 string bytes per text item. A different
    // address with equal contents only yields conservative (slightly larger) damage, never
    // missed damage.
    auto feed_families = [&]() {
        h.word(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&it.font.families())));
    };
    switch (it.op) {
        case PaintOp::kDrawBorder:
            h.dbl(it.widths.top);
            h.dbl(it.widths.right);
            h.dbl(it.widths.bottom);
            h.dbl(it.widths.left);
            h.bytes(&it.border_styles, sizeof(it.border_styles));
            h.bytes(&it.border_colors, sizeof(it.border_colors));
            m.flags |= kMetaOriginPoly;
            break;
        case PaintOp::kDrawReplaced:
            h.dbl(it.widths.top);
            h.dbl(it.baseline);
            h.dbl(it.font.font_size);
            m.flags |= kMetaOriginPoly;
            break;
        case PaintOp::kDrawLine:
            h.dbl(it.widths.top);
            h.dbl(it.baseline);
            h.dbl(it.font.font_size);
            h.u32(static_cast<uint32_t>(it.font.font_weight) |
                  (static_cast<uint32_t>(it.font.font_style) << 16));
            feed_families();
            break;
        case PaintOp::kDrawText:
            h.dbl(it.baseline);
            h.dbl(it.font.font_size);
            h.u32(static_cast<uint32_t>(it.font.font_weight) |
                  (static_cast<uint32_t>(it.font.font_style) << 16));
            feed_families();
            h.u32(static_cast<uint32_t>(it.text.size()));
            h.bytes(it.text.data(), it.text.size());
            break;
        case PaintOp::kFillRect:
            // Axis-aligned rects are integer-clip invariant: fill_rect intersects with the
            // integer clip first, discarding only partial-coverage pixels strictly outside
            // the clip; inside the clip blend_span and fill_polygons both write full alpha.
            break;
        case PaintOp::kPushClip:
        case PaintOp::kBeginOpacity:
            m.flags |= kMetaStackOp | kMetaStackPush;
            break;
        case PaintOp::kPopClip:
        case PaintOp::kEndOpacity:
            m.flags |= kMetaStackOp;
            break;
    }
    m.h2 = h.finish_b();
    m.h1 = h.finish_a();
    return m;
}

void DisplayList::begin_rebuild(size_t reserve_items) {
    items.reserve(reserve_items);
    if (meta.capacity() < reserve_items) meta.reserve(reserve_items);
    write_idx_ = 0;
    rebuilding_ = true;
}

void DisplayList::finish_rebuild() {
    items.resize(write_idx_);
    meta.resize(write_idx_);
    rebuilding_ = false;
}

namespace {

bool meta_origin_sensitive(const PaintItemMeta& m, bool fontless) {
    return (m.flags & kMetaOriginPoly) != 0 || (fontless && !(m.flags & kMetaStackOp));
}

bool fast_meta_equal(const PaintItemMeta& a, const PaintItemMeta& b) {
    return a.h1 == b.h1 && a.h2 == b.h2;
}

}  // namespace

DamageRect compute_display_list_damage(const DisplayList& prev, const DisplayList& next,
                                       const FontManager& fonts, int target_w, int target_h,
                                       double offset_y) {
    if (target_w <= 0 || target_h <= 0) return DamageRect{0, 0, 0, 0, false};
    if (prev.width != next.width || prev.height != next.height ||
        !(prev.canvas_color == next.canvas_color) || !prev.has_meta()) {
        return DamageRect{0, 0, target_w, target_h, true};
    }
    return compute_meta_damage(prev.meta, next, fonts, target_w, target_h, offset_y);
}

DamageRect compute_meta_damage(const std::vector<PaintItemMeta>& prev_meta,
                               const DisplayList& next, const FontManager& fonts,
                               int target_w, int target_h, double offset_y) {
    const DamageRect full_dmg{0, 0, target_w, target_h, true};
    if (target_w <= 0 || target_h <= 0) return DamageRect{0, 0, 0, 0, false};
    if (!next.has_meta() || prev_meta.size() != next.meta.size()) return full_dmg;
    const auto& a = prev_meta;
    const auto& b = next.meta;
    const size_t n = b.size();
    size_t lcp = 0;
    while (lcp < n && fast_meta_equal(a[lcp], b[lcp])) ++lcp;
    if (lcp == n) return DamageRect{0, 0, 0, 0, false};
    size_t lcs = 0;
    while (lcs < n - lcp && fast_meta_equal(a[n - 1 - lcs], b[n - 1 - lcs])) ++lcs;

    const bool frac_y = !near_integral(offset_y);
    const int64_t dy_int = frac_y ? 0 : static_cast<int64_t>(std::llround(offset_y));
    IntBox dmg;
    for (size_t i = lcp; i < n - lcs; ++i) {
        dmg = union_box(dmg, shift_meta_box(a[i], offset_y, frac_y, dy_int, target_w, target_h));
        dmg = union_box(dmg, shift_meta_box(b[i], offset_y, frac_y, dy_int, target_w, target_h));
    }
    // Stack ops have empty own bounds, but changing kBeginOpacity (group alpha) or kPushClip
    // repaints every pixel inside the opened scope — including when all children and the
    // matching close op were trimmed into the common suffix. Only paid when a stack op
    // appears in the differing middle (never on plain text/background/border color edits).
    bool middle_has_stack = false;
    for (size_t i = lcp; i < n - lcs && !middle_has_stack; ++i) {
        if (((a[i].flags ^ b[i].flags) & kMetaStackOp) || !fast_meta_equal(a[i], b[i])) {
            if ((a[i].flags | b[i].flags) & kMetaStackOp) middle_has_stack = true;
        }
    }
    if (middle_has_stack) {
        struct GroupScan {
            std::vector<IntBox> open_box;
            int depth_entry = 0;
            int depth_mid = 0;
            bool balanced = true;
        };
        auto scan_groups = [&](const std::vector<PaintItemMeta>& m) {
            GroupScan gs;
            gs.open_box.assign(n, IntBox{});
            std::vector<std::pair<size_t, IntBox>> stk;
            stk.reserve(16);
            stk.emplace_back(n, IntBox{});
            for (size_t i = 0; i < n; ++i) {
                if (i == lcp) gs.depth_entry = static_cast<int>(stk.size()) - 1;
                if (i == n - lcs) gs.depth_mid = static_cast<int>(stk.size()) - 1;
                const uint32_t f = m[i].flags;
                if (f & kMetaStackOp) {
                    if (f & kMetaStackPush) {
                        stk.emplace_back(i, IntBox{});
                    } else {
                        if (stk.size() <= 1) {
                            gs.balanced = false;
                            return gs;
                        }
                        const auto [open_idx, box] = stk.back();
                        stk.pop_back();
                        if (open_idx < n) gs.open_box[open_idx] = box;
                        stk.back().second = union_box(stk.back().second, box);
                    }
                } else {
                    const IntBox ib =
                        shift_meta_box(m[i], offset_y, frac_y, dy_int, target_w, target_h);
                    stk.back().second = union_box(stk.back().second, ib);
                }
            }
            if (stk.size() != 1) gs.balanced = false;
            return gs;
        };
        const GroupScan ga = scan_groups(a);
        const GroupScan gb = scan_groups(b);
        if (!ga.balanced || !gb.balanced || ga.depth_entry != gb.depth_entry ||
            ga.depth_mid != gb.depth_mid) {
            return full_dmg;
        }
        for (size_t i = lcp; i < n - lcs; ++i) {
            if ((a[i].flags & kMetaStackOp) != (b[i].flags & kMetaStackOp)) return full_dmg;
            if ((b[i].flags & kMetaStackPush) && !fast_meta_equal(a[i], b[i])) {
                dmg = union_box(dmg, ga.open_box[i]);
                dmg = union_box(dmg, gb.open_box[i]);
            }
        }
    }
    if (dmg.empty()) return DamageRect{0, 0, 0, 0, false};

    const int64_t full_area = static_cast<int64_t>(target_w) * static_cast<int64_t>(target_h);
    auto too_large = [&](const IntBox& d) {
        const int64_t area = static_cast<int64_t>(d.x1 - d.x0) * static_cast<int64_t>(d.y1 - d.y0);
        return area * 100 >= full_area * 45;
    };
    if (too_large(dmg)) return full_dmg;

    const bool fontless = fonts.loaded_font_count() == 0;
    auto touches = [&](const IntBox& ib) {
        return !ib.empty() && ib.x1 > dmg.x0 && ib.x0 < dmg.x1 && ib.y1 > dmg.y0 && ib.y0 < dmg.y1;
    };
    auto fold_box = [&](const IntBox& ib) {
        if (!touches(ib)) return false;
        if (ib.x0 >= dmg.x0 && ib.y0 >= dmg.y0 && ib.x1 <= dmg.x1 && ib.y1 <= dmg.y1) return false;
        dmg = union_box(dmg, ib);
        return true;
    };
    for (size_t iter = 0; iter <= n; ++iter) {
        bool grew = false;
        for (size_t i = 0; i < n; ++i) {
            const PaintItemMeta& m = b[i];
            if (!meta_origin_sensitive(m, fontless)) continue;
            const IntBox coarse = shift_meta_box(m, offset_y, frac_y, dy_int, target_w, target_h);
            if (coarse.empty() || coarse.x1 <= dmg.x0 || coarse.x0 >= dmg.x1 ||
                coarse.y1 <= dmg.y0 || coarse.y0 >= dmg.y1) {
                continue;
            }
            const DisplayItem& it = next.items[i];
            if (it.op == PaintOp::kDrawBorder) {
                // Borders only paint in their 4 edge bands (miters in corner squares, dash/dot
                // caps within +-w/2 outside and <=w inside). Damage wholly inside the padding
                // box never touches border pixels; decompose into bands to avoid swallowing
                // an entire bordered container for an interior text change.
                const double rx = it.rect.x, ry = it.rect.y + offset_y;
                const double rr = rx + it.rect.width, rb = ry + it.rect.height;
                const double wt = std::max(0.0, it.widths.top);
                const double wr = std::max(0.0, it.widths.right);
                const double wb = std::max(0.0, it.widths.bottom);
                const double wl = std::max(0.0, it.widths.left);
                auto band = [&](double x0, double y0, double x1, double y1) {
                    PaintItemMeta bm{};
                    bm.x0 = fast_floor_i32(x0);
                    bm.y0 = fast_floor_i32(y0);
                    bm.x1 = fast_ceil_i32(x1);
                    bm.y1 = fast_ceil_i32(y1);
                    return shift_meta_box(bm, 0.0, false, 0, target_w, target_h);
                };
                const double wmax = std::max({wt, wr, wb, wl});
                const IntBox bt = wt > 0.0 ? band(rx - wmax * 0.5 - 2.0, ry - wt * 0.5 - 2.0,
                                                  rr + wmax * 0.5 + 2.0, ry + wt + 2.0) : IntBox{};
                const IntBox bb = wb > 0.0 ? band(rx - wmax * 0.5 - 2.0, rb - wb - 2.0,
                                                  rr + wmax * 0.5 + 2.0, rb + wb * 0.5 + 2.0) : IntBox{};
                const IntBox bl = wl > 0.0 ? band(rx - wl * 0.5 - 2.0, ry - wmax * 0.5 - 2.0,
                                                  rx + wl + 2.0, rb + wmax * 0.5 + 2.0) : IntBox{};
                const IntBox br = wr > 0.0 ? band(rr - wr - 2.0, ry - wmax * 0.5 - 2.0,
                                                  rr + wr * 0.5 + 2.0, rb + wmax * 0.5 + 2.0) : IntBox{};
                if (touches(bt) || touches(bb) || touches(bl) || touches(br)) {
                    const IntBox before = dmg;
                    dmg = union_box(dmg, bt);
                    dmg = union_box(dmg, bb);
                    dmg = union_box(dmg, bl);
                    dmg = union_box(dmg, br);
                    // Anchor the border's top-left so fill_polygons computes the exact same
                    // (x0, y0) == (origin_x, origin_y) as an unclipped full-frame pass even
                    // when only the right or bottom band was touched.
                    const IntBox anchor = band(rx - wl * 0.5 - 2.0, ry - wt * 0.5 - 2.0,
                                               rx - wl * 0.5 - 1.0, ry - wt * 0.5 - 1.0);
                    dmg = union_box(dmg, anchor);
                    if (dmg.x0 != before.x0 || dmg.y0 != before.y0 ||
                        dmg.x1 != before.x1 || dmg.y1 != before.y1) {
                        grew = true;
                    }
                }
            } else {
                grew |= fold_box(coarse);
            }
            if (too_large(dmg)) return full_dmg;
        }
        if (!grew) break;
    }
    return DamageRect{dmg.x0, dmg.y0, dmg.x1, dmg.y1, false};
}

Bitmap render_page(const layout::LayoutTree& tree, int viewport_width, int viewport_height,
                   FontManager& fonts, const PaintOptions& opts, GlyphCache* cache) {
    DisplayList list = build_display_list(tree, viewport_width, viewport_height, opts);
    Bitmap bmp(viewport_width, viewport_height, list.canvas_color);
    render_display_list(list, bmp, fonts, cache);
    return bmp;
}

}  // namespace toy::paint

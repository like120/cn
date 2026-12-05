#include "toy/paint/paint.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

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

class DisplayListBuilder {
public:
    DisplayListBuilder(const layout::LayoutTree& tree, int vw, int vh, DisplayList& out,
                       const PaintOptions& opts)
        : tree_(tree), opts_(opts), list_(out) {
        list_.items.clear();
        list_.width = vw;
        list_.height = vh;
        list_.canvas_color = opts.canvas_background;
    }

    void run() {
        const LayoutBoxId root = tree_.root();
        if (!root) return;
        // At most ~1 paint item per laid-out fragment on typical pages (large: 52.7k items
        // for 106k boxes); avoids reserving 2x (~39 MB) for a half-full item array.
        list_.items.reserve(tree_.boxes().size());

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

void draw_replaced(Canvas& canvas, const DisplayItem& it) {
    if (it.widths.top >= 100.0) {
        // Geometric list marker (::marker disc/circle/square) centered on baseline - 0.3em.
        const auto kind = static_cast<style::ListStyleType>(static_cast<int>(it.widths.top) - 100);
        const double size = std::max(3.0, it.font.font_size * 0.32);
        const double cx = it.rect.x + it.rect.width * 0.42;
        const double cy = it.baseline - it.font.font_size * 0.32;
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
    const Rect r = it.rect;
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
}

void render_display_list(const DisplayList& list, Bitmap& target, FontManager& fonts,
                         GlyphCache* cache) {
    GlyphCache local_cache;
    GlyphCache& glyphs = cache ? *cache : local_cache;

    // Use an explicit stack of {Canvas, opacity} — Canvas holds a Bitmap& so it is stable
    // as long as its Bitmap is owned by unique_ptr / target reference.
    struct CanvasEntry {
        std::unique_ptr<Canvas> canvas;
        std::unique_ptr<Bitmap> owned;
        double opacity = 1.0;
    };
    std::vector<CanvasEntry> stack;
    stack.push_back(CanvasEntry{std::make_unique<Canvas>(target), nullptr, 1.0});

    for (const auto& it : list.items) {
        Canvas& c = *stack.back().canvas;
        // Conservative viewport/clip culling (never cull clip/opacity stack ops).
        // Generous 1–2em margins around text baselines guarantee no glyph overhang is lost;
        // kFillRect uses zero pad (fill_rect intersects with the exact same clip rect).
        if (it.op != PaintOp::kPushClip && it.op != PaintOp::kPopClip &&
            it.op != PaintOp::kBeginOpacity && it.op != PaintOp::kEndOpacity) {
            const Rect clip = c.current_clip();
            if (it.op == PaintOp::kDrawText || it.op == PaintOp::kDrawLine) {
                const double pad = it.font.font_size > 0 ? it.font.font_size : 0.0;
                const double top = std::min(it.rect.y, it.baseline - 2.0 * pad);
                const double bottom = std::max(it.rect.bottom(), it.baseline + pad);
                if (bottom < clip.y || top > clip.bottom() ||
                    it.rect.right() + pad < clip.x || it.rect.x - pad > clip.right()) {
                    continue;
                }
            } else if (it.rect.bottom() < clip.y || it.rect.y > clip.bottom() ||
                       it.rect.right() < clip.x || it.rect.x > clip.right()) {
                continue;
            }
        }
        switch (it.op) {
            case PaintOp::kFillRect:
                c.fill_rect(it.rect, it.color, it.opacity);
                break;
            case PaintOp::kDrawBorder:
                c.draw_border(it.rect, it.widths, it.border_styles, it.border_colors, it.opacity);
                break;
            case PaintOp::kDrawLine: {
                const int kind = static_cast<int>(it.widths.top);
                const FontFace face = fonts.select(it.font.families(), it.font.font_weight,
                                                   it.font.font_style);
                double thick = std::max(1.0, std::round(it.font.font_size / 14.0));
                double y = it.baseline;
                if (kind == 1) {
                    const double off = face.font ? face.font->underline_offset_px(it.font.font_size)
                                                 : it.font.font_size * 0.10;
                    if (face.font) thick = face.font->underline_thickness_px(it.font.font_size);
                    y = it.baseline + off;
                } else if (kind == 2) {
                    double asc = it.font.font_size * 0.9;
                    if (face.font) asc = face.font->metrics_px(it.font.font_size).ascent;
                    y = it.baseline - asc;
                } else {
                    double xh = it.font.font_size * 0.5;
                    if (face.font) xh = face.font->metrics_px(it.font.font_size).x_height;
                    y = it.baseline - xh * 0.55;
                }
                c.fill_line(it.rect.x, it.rect.right(), y, thick, it.color, it.opacity);
                break;
            }
            case PaintOp::kDrawReplaced:
                draw_replaced(c, it);
                break;
            case PaintOp::kPushClip:
                c.push_clip(it.rect);
                break;
            case PaintOp::kPopClip:
                c.pop_clip();
                break;
            case PaintOp::kBeginOpacity: {
                auto offscreen = std::make_unique<Bitmap>(target.width(), target.height(),
                                                          css::Color::transparent());
                CanvasEntry next;
                next.canvas = std::make_unique<Canvas>(*offscreen);
                next.canvas->push_clip(c.current_clip());
                next.opacity = it.opacity;
                next.owned = std::move(offscreen);
                stack.push_back(std::move(next));
                break;
            }
            case PaintOp::kEndOpacity: {
                if (stack.size() > 1) {
                    CanvasEntry top = std::move(stack.back());
                    stack.pop_back();
                    stack.back().canvas->composite_bitmap(*top.owned, top.opacity);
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
                            c.draw_border(Rect{px, it.baseline - it.font.font_size * 0.75, w,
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
                const int base_y = static_cast<int>(std::lround(it.baseline));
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

Bitmap render_page(const layout::LayoutTree& tree, int viewport_width, int viewport_height,
                   FontManager& fonts, const PaintOptions& opts, GlyphCache* cache) {
    DisplayList list = build_display_list(tree, viewport_width, viewport_height, opts);
    Bitmap bmp(viewport_width, viewport_height, list.canvas_color);
    render_display_list(list, bmp, fonts, cache);
    return bmp;
}

}  // namespace toy::paint

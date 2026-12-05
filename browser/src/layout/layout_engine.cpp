#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "toy/layout/layout_tree.hpp"
#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::layout {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// CSS 2.2 §8.3.1 adjoining margin collapse rule.
double collapse_margins(double a, double b) {
    if (a >= 0.0 && b >= 0.0) return std::max(a, b);
    if (a < 0.0 && b < 0.0) return std::min(a, b);
    return a + b;
}

double non_neg(double v) { return v < 0.0 ? 0.0 : v; }

bool preserves_newlines(style::WhiteSpace ws) {
    return ws == style::WhiteSpace::kPre || ws == style::WhiteSpace::kPreWrap ||
           ws == style::WhiteSpace::kPreLine;
}

bool preserves_spaces(style::WhiteSpace ws) {
    return ws == style::WhiteSpace::kPre || ws == style::WhiteSpace::kPreWrap;
}

bool allows_soft_wrap(style::WhiteSpace ws) {
    return ws != style::WhiteSpace::kPre && ws != style::WhiteSpace::kNowrap;
}

bool is_breakable_cjk_left(uint32_t cp) {
    // Opening punctuation cannot end a line (basic kinsoku).
    return cp == 0x3008 || cp == 0x300A || cp == 0x300C || cp == 0x300E ||
           cp == 0x3010 || cp == 0x3014 || cp == 0x3016 || cp == 0x3018 ||
           cp == 0x301A || cp == 0xFF08 || cp == 0xFF3B || cp == 0xFF5B;
}

std::string to_roman(int n, bool upper) {
    if (n <= 0 || n > 3999) return std::to_string(n);
    static constexpr std::pair<int, const char*> kVals[] = {
        {1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"},
        {50, "l"},   {40, "xl"},  {10, "x"},  {9, "ix"},   {5, "v"},   {4, "iv"}, {1, "i"}};
    std::string out;
    for (const auto& [v, sym] : kVals) {
        while (n >= v) {
            out += sym;
            n -= v;
        }
    }
    if (upper) {
        for (char& c : out) c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

std::string to_alpha(int n, bool upper) {
    if (n <= 0) return std::to_string(n);
    std::string out;
    while (n > 0) {
        --n;
        out.insert(out.begin(), static_cast<char>((upper ? 'A' : 'a') + (n % 26)));
        n /= 26;
    }
    return out;
}

struct InlineMetrics {
    FontMetrics fm;
    double line_height = 0.0;
    double above = 0.0;  // distance above baseline including half-leading
    double below = 0.0;  // distance below baseline including half-leading
};

class LayoutEngine {
public:
    LayoutEngine(LayoutTree& tree, const TextMeasurer& measurer, const LayoutOptions& opts)
        : tree_(tree), m_(measurer), opts_(opts),
          text_cache_(tree.styles().nodes().size()) {}

    void run() {
        const LayoutBoxId root = tree_.root();
        if (!root) return;
        const auto& st = tree_.style_of(root);
        const HorizontalSpec hs = resolve_block_horizontal(st, opts_.viewport_width, false, opts_.viewport_width);
        const VerticalSpec vs = resolve_vertical(st, opts_.viewport_width);
        const double x = hs.margin_left;
        const double y = vs.margin_top;
        (void)layout_block_interior(root, x, y, hs, vs, opts_.viewport_height, 1);

        double max_r = opts_.viewport_width;
        double max_b = tree_[root].border_box.bottom() + vs.margin_bottom;
        for (const auto& b : tree_.boxes()) {
            if (b.id == kNullBox) continue;
            max_r = std::max(max_r, b.border_box.right());
            max_b = std::max(max_b, b.border_box.bottom());
        }
        tree_.set_document_extent(max_r, std::max(opts_.viewport_height, max_b));
    }

private:
    struct HorizontalSpec {
        double margin_left = 0.0, margin_right = 0.0;
        double border_left = 0.0, border_right = 0.0;
        double padding_left = 0.0, padding_right = 0.0;
        double content_width = 0.0;
        double h_extras() const {
            return border_left + border_right + padding_left + padding_right;
        }
    };

    struct VerticalSpec {
        double margin_top = 0.0, margin_bottom = 0.0;
        double border_top = 0.0, border_bottom = 0.0;
        double padding_top = 0.0, padding_bottom = 0.0;
    };

    struct FlowResult {
        double bottom_collapsed = 0.0;
        bool bottom_collapses_out = false;
    };

    static InlineMetrics compute_inline_metrics(const TextMeasurer& m,
                                                const style::ComputedStyle& st) {
        const FontMetrics fm = m.metrics(st);
        const double lh = used_line_height(st, fm);
        const double half_leading = (lh - (fm.ascent + fm.descent)) * 0.5;
        return InlineMetrics{fm, lh, fm.ascent + half_leading, fm.descent + half_leading};
    }

    bool is_baseline_valign(style::StyleNodeId sid, const style::ComputedStyle& st) const {
        if (sid != style::kNullStyleNode && sid < text_cache_.size()) {
            (void)cached_inline_metrics(sid, st);
            return text_cache_[sid].baseline_valign;
        }
        return st.vertical_align.is_auto() &&
               (st.vertical_align_keyword.empty() || st.vertical_align_keyword == "baseline");
    }

    // Font metrics / half-leading / space advance are pure functions of ComputedStyle,
    // which is immutable for the duration of a layout pass. Cache per StyleNodeId so
    // repeated words/spaces on many lines skip FontManager::select + TTF metric scaling.
    const InlineMetrics& cached_inline_metrics(style::StyleNodeId sid,
                                               const style::ComputedStyle& st) const {
        if (sid != style::kNullStyleNode && sid < text_cache_.size()) {
            auto& e = text_cache_[sid];
            if (!e.has_im) {
                e.im = compute_inline_metrics(m_, st);
                e.baseline_valign = st.vertical_align.is_auto() &&
                                    (st.vertical_align_keyword.empty() ||
                                     st.vertical_align_keyword == "baseline");
                e.has_im = true;
            }
            return e.im;
        }
        scratch_im_ = compute_inline_metrics(m_, st);
        return scratch_im_;
    }

    double cached_space_width(style::StyleNodeId sid, const style::ComputedStyle& st) const {
        if (sid != style::kNullStyleNode && sid < text_cache_.size()) {
            auto& e = text_cache_[sid];
            if (!e.has_space) {
                e.space_width = m_.measure(" ", st);
                e.has_space = true;
            }
            return e.space_width;
        }
        return m_.measure(" ", st);
    }

    VerticalSpec resolve_vertical(const style::ComputedStyle& st, double cb_width) const {
        // CSS 2.2 §8.3 / §8.4: vertical margin & padding percentages resolve
        // against the WIDTH of the containing block.
        return VerticalSpec{
            st.margin.top.resolve(cb_width, 0.0),
            st.margin.bottom.resolve(cb_width, 0.0),
            st.border_width.top,
            st.border_width.bottom,
            non_neg(st.padding.top.resolve(cb_width, 0.0)),
            non_neg(st.padding.bottom.resolve(cb_width, 0.0)),
        };
    }

    HorizontalSpec resolve_block_horizontal(const style::ComputedStyle& st, double cb_width,
                                            bool shrink_to_fit, double available_width,
                                            std::optional<double> shrink_width = std::nullopt) {
        HorizontalSpec hs;
        hs.border_left = st.border_width.left;
        hs.border_right = st.border_width.right;
        hs.padding_left = non_neg(st.padding.left.resolve(cb_width, 0.0));
        hs.padding_right = non_neg(st.padding.right.resolve(cb_width, 0.0));

        const bool ml_auto = st.margin.left.is_auto();
        const bool mr_auto = st.margin.right.is_auto();
        double ml = st.margin.left.resolve(cb_width, 0.0);
        double mr = st.margin.right.resolve(cb_width, 0.0);

        auto box_to_content = [&](double specified) {
            return st.box_sizing == style::BoxSizing::kBorderBox
                       ? non_neg(specified - hs.h_extras())
                       : non_neg(specified);
        };
        auto content_to_box = [&](double content) {
            return st.box_sizing == style::BoxSizing::kBorderBox ? content + hs.h_extras() : content;
        };

        std::optional<double> w;
        if (!st.width.is_auto()) {
            w = box_to_content(st.width.resolve(cb_width, 0.0));
        } else if (shrink_width) {
            w = box_to_content(*shrink_width);
        }
        const double min_w = box_to_content(non_neg(st.min_width.resolve(cb_width, 0.0)));
        const std::optional<double> max_w = st.max_width.is_none()
                                                ? std::nullopt
                                                : std::optional<double>(box_to_content(
                                                      non_neg(st.max_width.resolve(cb_width, kInf))));
        auto clamp_w = [&](double cw) {
            cw = std::max(cw, min_w);
            if (max_w) cw = std::min(cw, *max_w);
            return non_neg(cw);
        };

        if (shrink_to_fit) {
            // CSS 2.2 §10.3.9 inline-block auto width:
            //   min(max(preferred_minimum, available), preferred)
            // then margin:auto resolves to 0 (§10.3.9).
            ml = ml_auto ? 0.0 : ml;
            mr = mr_auto ? 0.0 : mr;
            const double avail_content = std::max(0.0, available_width - hs.h_extras() - ml - mr);
            hs.content_width = clamp_w(w ? std::min(*w, avail_content) : avail_content);
            if (!w && shrink_width) hs.content_width = clamp_w(*shrink_width);
            hs.margin_left = ml;
            hs.margin_right = mr;
            return hs;
        }

        // CSS 2.2 §10.3.3 normal-flow block width equation.
        if (!w) {
            ml = ml_auto ? 0.0 : ml;
            mr = mr_auto ? 0.0 : mr;
            double cw = cb_width - (ml + hs.h_extras() + mr);
            if (cw < 0.0) {
                cw = 0.0;
                mr = cb_width - (ml + hs.h_extras());  // may go negative
            }
            hs.content_width = clamp_w(cw);
            // If min-width pushed width past available, over-constrained: adjust mr (LTR).
            mr = cb_width - (ml + hs.h_extras() + hs.content_width);
        } else {
            double cw = clamp_w(*w);
            if (ml_auto && mr_auto) {
                const double rem = cb_width - (hs.h_extras() + cw);
                ml = mr = rem * 0.5;
            } else if (ml_auto) {
                ml = cb_width - (hs.h_extras() + cw + mr);
            } else if (mr_auto) {
                mr = cb_width - (ml + hs.h_extras() + cw);
            } else {
                // Over-constrained in LTR: margin-right is recomputed (§10.3.3).
                mr = cb_width - (ml + hs.h_extras() + cw);
            }
            hs.content_width = cw;
        }
        (void)content_to_box;
        hs.margin_left = ml;
        hs.margin_right = mr;
        return hs;
    }

    std::optional<double> resolve_definite(const style::Size& sz, std::optional<double> cb_height,
                                           double extras, style::BoxSizing bs, double fallback) const {
        if (sz.is_auto() || sz.is_none()) return std::nullopt;
        if (sz.kind == style::Size::Kind::kPercent && !cb_height) return std::nullopt;
        double v = sz.resolve(cb_height.value_or(0.0), fallback);
        if (bs == style::BoxSizing::kBorderBox) v -= extras;
        return non_neg(v);
    }

    // Returns whether `height` resolves to a definite content height.
    std::optional<double> box_explicit_height(const style::ComputedStyle& st,
                                              std::optional<double> cb_height,
                                              double v_extras) const {
        return resolve_definite(st.height, cb_height, v_extras, st.box_sizing, 0.0);
    }

    struct TopChain {
        double margin = 0.0;
        bool solid = false;  // true if chain terminates at a real (non-empty) border box
    };

    // CSS 2.2 §8.3.1: walks down first in-flow block children (and across wholly
    // empty transparent siblings) whose top margins collapse together. Every box
    // visited has its top margin marked absorbed; the combined margin is committed
    // BEFORE the outermost box's border box, so border boxes never cover their own
    // collapsed top margin.
    TopChain chain_of(LayoutBoxId id, double cb_width, std::optional<double> cb_height) {
        const auto& box = tree_[id];
        const auto& st = tree_.style_of(id);
        const bool anon = box.type == BoxType::kAnonymousBlock;
        const VerticalSpec vs = anon ? VerticalSpec{} : resolve_vertical(st, cb_width);
        tree_[id].top_margin_absorbed = true;

        double m = vs.margin_top;
        if (box.is_bfc_root || vs.border_top > 0.0 || vs.padding_top > 0.0) {
            return {m, true};
        }
        const double v_extras = vs.border_top + vs.border_bottom + vs.padding_top + vs.padding_bottom;
        const auto explicit_h = anon ? std::nullopt : box_explicit_height(st, cb_height, v_extras);
        const auto min_h = anon ? std::optional<double>(0.0)
                                : resolve_definite(st.min_height, cb_height, v_extras,
                                                   st.box_sizing, 0.0);
        const bool bottom_open = !box.is_bfc_root && !explicit_h && (!min_h || *min_h == 0.0) &&
                                 vs.border_bottom == 0.0 && vs.padding_bottom == 0.0;

        if (box.has_inline_children) return {m, true};
        if (box.children.empty()) return {m, !bottom_open};

        double inner_w = cb_width;
        if (!anon) {
            const HorizontalSpec hs = resolve_block_horizontal(st, cb_width, false, cb_width);
            inner_w = hs.content_width;
        }
        double inner = 0.0;
        bool solid = false;
        for (LayoutBoxId c : box.children) {
            TopChain sub = chain_of(c, inner_w, explicit_h);
            inner = collapse_margins(inner, sub.margin);
            if (sub.solid) {
                solid = true;
                break;
            }
            const VerticalSpec cvs = tree_[c].type == BoxType::kAnonymousBlock
                                         ? VerticalSpec{}
                                         : resolve_vertical(tree_.style_of(c), inner_w);
            inner = collapse_margins(inner, cvs.margin_bottom);
        }
        m = collapse_margins(m, inner);
        if (solid) return {m, true};
        return {m, !bottom_open};
    }

    FlowResult layout_block_interior(LayoutBoxId id, double abs_x, double abs_y,
                                     const HorizontalSpec& hs, const VerticalSpec& vs,
                                     std::optional<double> cb_height, int list_ordinal) {
        const auto& st = tree_.style_of(id);
        tree_[id].border_box = Rect{abs_x, abs_y, hs.content_width + hs.h_extras(), 0.0};
        tree_[id].margin = EdgeSizes{vs.margin_top, hs.margin_right, vs.margin_bottom, hs.margin_left};
        tree_[id].border = EdgeSizes{vs.border_top, hs.border_right, vs.border_bottom, hs.border_left};
        tree_[id].padding = EdgeSizes{vs.padding_top, hs.padding_right, vs.padding_bottom, hs.padding_left};
        const bool is_bfc_root = tree_[id].is_bfc_root;
        // tree_[id].children is stable across recursive layout: layout_ifc (has_inline branch)
        // detaches it before any child placement and place_list_marker appends after this scope.
        const std::vector<LayoutBoxId>& child_ids = tree_[id].children;

        const double v_extras = vs.border_top + vs.border_bottom + vs.padding_top + vs.padding_bottom;
        // CSS 2.2 §9.2.1.1: anonymous blocks carry ONLY inherited properties from their
        // originating element (style_of() falls back to the parent). Non-inherited
        // height / min-height / max-height must never leak onto anonymous wrappers —
        // otherwise e.g. body { min-height: 100vh } stretches every leading anonymous
        // inline run to a full viewport and pushes all following blocks off-screen.
        const bool is_anon = tree_[id].type == BoxType::kAnonymousBlock;
        std::optional<double> explicit_h =
            is_anon ? std::nullopt : box_explicit_height(st, cb_height, v_extras);
        std::optional<double> min_h =
            is_anon ? std::nullopt
                    : resolve_definite(st.min_height, cb_height, v_extras, st.box_sizing, 0.0);
        std::optional<double> max_h =
            (is_anon || st.max_height.is_none())
                ? std::nullopt
                : resolve_definite(st.max_height, cb_height, v_extras, st.box_sizing, kInf);

        const double content_x = abs_x + hs.border_left + hs.padding_left;
        const double content_y = abs_y + vs.border_top + vs.padding_top;

        const bool has_inline = tree_[id].has_inline_children;

        double content_height = 0.0;
        FlowResult fr;

        if (has_inline) {
            // Percentage heights inside inline-blocks resolve against this box's own
            // definite content height (if any), never an ancestor's height.
            content_height = layout_ifc(id, content_x, content_y, hs.content_width, explicit_h);
        } else if (!child_ids.empty()) {
            double cursor = 0.0;
            double pending = 0.0;
            int next_ordinal = 1;
            for (LayoutBoxId child : child_ids) {
                const int child_ordinal = next_ordinal;
                if (tree_.style_of(child).display == style::Display::kListItem) ++next_ordinal;
                place_block_in_flow(child, content_x, content_y, hs.content_width, explicit_h,
                                    cursor, pending, child_ordinal);
            }
            const bool min_zero = !min_h || *min_h == 0.0;
            const bool can_collapse_bottom = !is_bfc_root && !explicit_h && min_zero &&
                                             vs.border_bottom == 0.0 && vs.padding_bottom == 0.0;
            if (can_collapse_bottom) {
                content_height = cursor;
                fr.bottom_collapsed = pending;
                fr.bottom_collapses_out = true;
            } else {
                content_height = cursor + pending;
            }
        } else {
            content_height = 0.0;
        }

        if (explicit_h) {
            content_height = *explicit_h;
        } else if (min_h) {
            content_height = std::max(content_height, *min_h);
        }
        if (max_h) content_height = std::min(content_height, *max_h);
        tree_[id].border_box.height = non_neg(content_height) + v_extras;

        if (tree_[id].type == BoxType::kBlock && tree_[id].style_node != style::kNullStyleNode &&
            st.display == style::Display::kListItem &&
            st.list_style_type != style::ListStyleType::kNone) {
            place_list_marker(id, list_ordinal);
        }
        return fr;
    }

    void place_block_in_flow(LayoutBoxId child, double content_x, double content_y, double cb_width,
                             std::optional<double> cb_height, double& cursor, double& pending,
                             int list_ordinal) {
        HorizontalSpec hs;
        VerticalSpec vs;
        if (tree_[child].type == BoxType::kAnonymousBlock) {
            hs.content_width = cb_width;
        } else {
            const auto& st = tree_.style_of(child);
            hs = resolve_block_horizontal(st, cb_width, false, cb_width);
            vs = resolve_vertical(st, cb_width);
        }

        bool empty_chain = false;
        double empty_pending = 0.0;
        if (tree_[child].top_margin_absorbed) {
            // Margin already folded & committed above an ancestor's border box.
            empty_chain = tree_[child].children.empty() && !tree_[child].is_bfc_root &&
                          vs.border_bottom == 0.0 && vs.padding_bottom == 0.0;
            (void)empty_chain;
        } else {
            const TopChain tc = chain_of(child, cb_width, cb_height);
            pending = collapse_margins(pending, tc.margin);
            if (tc.solid) {
                cursor += pending;
                pending = 0.0;
            } else {
                empty_chain = true;
                empty_pending = pending;
            }
        }

        const double child_border_y = content_y + cursor;
        const double child_x = content_x + hs.margin_left;
        const FlowResult fr =
            layout_block_interior(child, child_x, child_border_y, hs, vs, cb_height, list_ordinal);
        cursor = (child_border_y - content_y) + tree_[child].border_box.height;
        if (empty_chain) {
            pending = collapse_margins(empty_pending, vs.margin_bottom);
        } else if (fr.bottom_collapses_out) {
            pending = collapse_margins(fr.bottom_collapsed, vs.margin_bottom);
        } else {
            pending = vs.margin_bottom;
        }
    }

    // ---- Intrinsic (preferred / preferred-minimum) width estimation ----
    struct IntrinsicAcc {
        double max_pref = 0.0;
        double cur_pref = 0.0;
        double max_min = 0.0;
        bool pending_space = false;
        double space_width = 0.0;
    };

    void accumulate_word(IntrinsicAcc& acc, std::string_view word, const style::ComputedStyle& st,
                         bool breakable_after) const {
        if (acc.pending_space) {
            acc.cur_pref += acc.space_width;
            acc.pending_space = false;
        }
        const double w = m_.measure(word, st);
        acc.cur_pref += w;
        acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
        if (!breakable_after) {
            // Track consecutive unbreakable atoms: handled by accumulating current
            // unbreakable width in `unbreakable_run` below via caller state.
        }
        acc.max_min = std::max(acc.max_min, w);
    }

    void intrinsic_inline(LayoutBoxId id, IntrinsicAcc& acc, double& unbreakable_run) const {
        const auto& box = tree_[id];
        const auto& st = tree_.style_of(id);
        if (box.type == BoxType::kText) {
            const style::WhiteSpace ws = st.white_space;
            std::string_view s = box.text;
            size_t i = 0;
            while (i < s.size()) {
                const size_t cp_start = i;
                const uint32_t cp = next_codepoint(s, i);
                if (cp == '\n' && preserves_newlines(ws)) {
                    acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
                    acc.cur_pref = 0.0;
                    acc.max_min = std::max(acc.max_min, unbreakable_run);
                    unbreakable_run = 0.0;
                    acc.pending_space = false;
                    continue;
                }
                if (util::is_ascii_whitespace(static_cast<char>(cp < 128 ? cp : 0)) && cp < 128) {
                    if (preserves_spaces(ws)) {
                        const double sw = cached_space_width(box.style_node, st);
                        acc.cur_pref += sw;
                        acc.max_min = std::max(acc.max_min, unbreakable_run);
                        unbreakable_run = 0.0;
                    } else {
                        acc.pending_space = true;
                        acc.space_width = cached_space_width(box.style_node, st);
                        acc.max_min = std::max(acc.max_min, unbreakable_run);
                        unbreakable_run = 0.0;
                    }
                    continue;
                }
                if (acc.pending_space) {
                    acc.cur_pref += acc.space_width;
                    acc.pending_space = false;
                }
                size_t word_end = i;
                if (is_cjk_ideograph(cp)) {
                    const double cw = m_.measure(s.substr(cp_start, i - cp_start), st);
                    acc.cur_pref += cw;
                    acc.max_min = std::max({acc.max_min, unbreakable_run, cw});
                    unbreakable_run = 0.0;
                    acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
                    continue;
                }
                // Consume Latin/ASCII run up to whitespace, CJK, or after hyphen.
                while (word_end < s.size()) {
                    const auto byte = static_cast<unsigned char>(s[word_end]);
                    if (byte < 0x80) {
                        if (util::is_ascii_whitespace(static_cast<char>(byte)) || byte == '-') break;
                        ++word_end;
                        continue;
                    }
                    const size_t p0 = word_end;
                    const uint32_t c2 = next_codepoint(s, word_end);
                    if (is_cjk_ideograph(c2)) {
                        word_end = p0;
                        break;
                    }
                }
                const double w = m_.measure(s.substr(cp_start, word_end - cp_start), st);
                acc.cur_pref += w;
                unbreakable_run += w;
                acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
                acc.max_min = std::max(acc.max_min, unbreakable_run);
                i = word_end;
            }
            return;
        }
        if (box.type == BoxType::kLineBreak) {
            acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
            acc.cur_pref = 0.0;
            acc.max_min = std::max(acc.max_min, unbreakable_run);
            unbreakable_run = 0.0;
            return;
        }
        if (box.type == BoxType::kInlineBlock) {
            const double extras = box.margin.horizontal() + box.border.horizontal() + box.padding.horizontal();
            const auto [pmin, pref] = intrinsic_block(id);
            if (acc.pending_space) {
                acc.cur_pref += acc.space_width;
                acc.pending_space = false;
            }
            const double p = pref + extras;
            const double m = pmin + extras;
            acc.cur_pref += p;
            unbreakable_run += m;
            acc.max_pref = std::max(acc.max_pref, acc.cur_pref);
            acc.max_min = std::max(acc.max_min, unbreakable_run);
            unbreakable_run = 0.0;
            return;
        }
        const double left_e = box.margin.left + box.border.left + box.padding.left;
        if (left_e > 0.0) {
            acc.cur_pref += left_e;
            unbreakable_run += left_e;
        }
        for (LayoutBoxId c : box.children) intrinsic_inline(c, acc, unbreakable_run);
        const double right_e = box.margin.right + box.border.right + box.padding.right;
        if (right_e > 0.0) {
            acc.cur_pref += right_e;
            unbreakable_run += right_e;
            acc.max_min = std::max(acc.max_min, unbreakable_run);
        }
    }

    std::pair<double, double> intrinsic_block(LayoutBoxId id) const {
        const auto& box = tree_[id];
        const auto& st = tree_.style_of(id);
        // Anonymous blocks have no width / border / padding / margin of their own;
        // style_of() returns the originating element's style, which must be ignored here.
        const bool is_anon = box.type == BoxType::kAnonymousBlock;
        double extras = 0.0;
        if (id != tree_.root() && !is_anon) {
            extras = (st.border_width.left + st.border_width.right) +
                     non_neg(st.padding.left.resolve(0.0, 0.0)) +
                     non_neg(st.padding.right.resolve(0.0, 0.0));
        }
        if (!is_anon && !st.width.is_auto() && st.width.kind == style::Size::Kind::kPx) {
            double w = st.width.value;
            if (st.box_sizing != style::BoxSizing::kBorderBox) w += extras;
            return {w, w};
        }
        const bool has_inline = box.has_inline_children;
        if (has_inline || box.type == BoxType::kText) {
            IntrinsicAcc acc;
            double unbreakable = 0.0;
            if (box.type == BoxType::kText) intrinsic_inline(id, acc, unbreakable);
            else {
                for (LayoutBoxId c : box.children) intrinsic_inline(c, acc, unbreakable);
            }
            acc.max_min = std::max(acc.max_min, unbreakable);
            return {acc.max_min + extras, acc.max_pref + extras};
        }
        double pmin = 0.0, pref = 0.0;
        for (LayoutBoxId c : box.children) {
            const bool child_anon = tree_[c].type == BoxType::kAnonymousBlock;
            const auto& cst = tree_.style_of(c);
            const double cm = child_anon ? 0.0 : (cst.margin.left.resolve(0.0, 0.0) +
                                                  cst.margin.right.resolve(0.0, 0.0));
            const auto [cmin, cpref] = intrinsic_block(c);
            pmin = std::max(pmin, cmin + cm);
            pref = std::max(pref, cpref + cm);
        }
        return {pmin + extras, pref + extras};
    }

    void shift_subtree(LayoutBoxId id, double dx, double dy) {
        auto& stack = shift_stack_;  // non-reentrant: no layout calls inside
        stack.clear();
        stack.push_back(id);
        while (!stack.empty()) {
            const LayoutBoxId cur = stack.back();
            stack.pop_back();
            tree_[cur].border_box.x += dx;
            tree_[cur].border_box.y += dy;
            for (LayoutBoxId c : tree_[cur].children) stack.push_back(c);
        }
    }

    // ---- Inline Formatting Context (CSS 2.2 §9.4.2 & §10.8) ----
    enum class AtomKind : uint8_t { kWord, kSpace, kOpen, kClose, kAtomic, kBreak };

    struct Atom {
        AtomKind kind = AtomKind::kWord;
        LayoutBoxId source_box = kNullBox;
        style::StyleNodeId inline_style_node = style::kNullStyleNode;
        size_t source_offset = 0;
        uint32_t text_len = 0;
        double width = 0.0;
        bool breakable = true;    // collapsible space vs preserved space
        bool synthesized = false; // synthesized spaces (pending collapse / tab expansion)
    };

    std::string_view atom_text(const Atom& a) const {
        if (a.synthesized) return std::string_view("        ", a.text_len);
        return std::string_view(tree_[a.source_box].text).substr(a.source_offset, a.text_len);
    }

    struct FlatState {
        const style::ComputedStyle* cur_style = nullptr;
        bool pending_space = false;
        style::StyleNodeId space_style_node = style::kNullStyleNode;
        bool at_line_start = true;
        bool any_visible = false;
    };

    void emit_pending_space(std::vector<Atom>& atoms, FlatState& fs) {
        if (!fs.pending_space) return;
        fs.pending_space = false;
        if (fs.at_line_start) return;  // §16.6.1: leading collapsible space removed
        Atom a;
        a.kind = AtomKind::kSpace;
        a.inline_style_node = fs.space_style_node;
        a.synthesized = true;
        a.text_len = 1;
        a.width = cached_space_width(fs.space_style_node, tree_.styles()[fs.space_style_node].style);
        a.breakable = true;
        atoms.push_back(std::move(a));
    }

    void flatten_inline(LayoutBoxId id, double avail_width, std::vector<Atom>& atoms, FlatState& fs) {
        const auto& box = tree_[id];
        switch (box.type) {
            case BoxType::kInline: {
                // Whitespace preceding <span>/<code> belongs to the parent inline
                // context, not the child (so background/border don't cover it).
                emit_pending_space(atoms, fs);
                fs.any_visible = true;
                Atom open;
                open.kind = AtomKind::kOpen;
                open.source_box = id;
                atoms.push_back(open);
                for (LayoutBoxId c : box.children) flatten_inline(c, avail_width, atoms, fs);
                emit_pending_space(atoms, fs);
                Atom close;
                close.kind = AtomKind::kClose;
                close.source_box = id;
                atoms.push_back(close);
                return;
            }
            case BoxType::kLineBreak: {
                fs.pending_space = false;
                Atom br;
                br.kind = AtomKind::kBreak;
                br.source_box = id;
                atoms.push_back(br);
                fs.at_line_start = true;
                fs.any_visible = true;
                return;
            }
            case BoxType::kInlineBlock: {
                emit_pending_space(atoms, fs);
                layout_atomic_inline_block(id, avail_width);
                Atom at;
                at.kind = AtomKind::kAtomic;
                at.source_box = id;
                at.width = tree_[id].margin_box().width;
                atoms.push_back(at);
                fs.at_line_start = false;
                fs.any_visible = true;
                return;
            }
            case BoxType::kText:
                break;
            default:
                return;
        }

        const auto& st = tree_.style_of(id);
        const style::WhiteSpace ws = st.white_space;
        const bool keep_nl = preserves_newlines(ws);
        const bool keep_sp = preserves_spaces(ws);
        const std::string_view s = box.text;
        size_t i = 0;
        int tab_col = 0;
        while (i < s.size()) {
            const size_t cp_start = i;
            const uint32_t cp = next_codepoint(s, i);
            if (cp == '\r' && i < s.size() && s[i] == '\n') {
                ++i;
            }
            if ((cp == '\n' || cp == '\r') && keep_nl) {
                fs.pending_space = false;
                Atom br;
                br.kind = AtomKind::kBreak;
                br.source_box = id;
                atoms.push_back(br);
                fs.at_line_start = true;
                fs.any_visible = true;
                tab_col = 0;
                continue;
            }
            if (cp < 128 && util::is_ascii_whitespace(static_cast<char>(cp))) {
                if (keep_sp) {
                    int count = 1;
                    if (cp == '\t') {
                        count = 8 - (tab_col % 8);  // CSS 2.2 §16.6.1: 8-space tab stops
                    }
                    Atom a;
                    a.kind = AtomKind::kSpace;
                    a.source_box = id;
                    a.inline_style_node = box.style_node;
                    a.synthesized = true;
                    a.text_len = static_cast<uint32_t>(count);
                    a.width = (count == 1)
                                  ? cached_space_width(box.style_node, st)
                                  : m_.measure(atom_text(a), st);
                    a.breakable = (ws == style::WhiteSpace::kPreWrap);
                    atoms.push_back(std::move(a));
                    fs.at_line_start = false;
                    fs.any_visible = true;
                    tab_col += count;
                } else {
                    fs.pending_space = true;
                    fs.space_style_node = box.style_node;
                }
                continue;
            }
            emit_pending_space(atoms, fs);
            if (is_cjk_ideograph(cp)) {
                // CJK character is its own break unit; merge following char into the
                // same atom when breaking before it is prohibited (kinsoku).
                size_t end = i;
                if (is_breakable_cjk_left(cp) && end < s.size()) {
                    size_t look = end;
                    const uint32_t nxt = next_codepoint(s, look);
                    if (!(nxt < 128 && util::is_ascii_whitespace(static_cast<char>(nxt)))) {
                        end = look;
                    }
                } else if (end < s.size()) {
                    size_t look = end;
                    const uint32_t nxt = next_codepoint(s, look);
                    if (is_line_start_prohibited(nxt)) end = look;
                }
                Atom a;
                a.kind = AtomKind::kWord;
                a.source_box = id;
                a.inline_style_node = box.style_node;
                                a.source_offset = cp_start;
                a.text_len = static_cast<uint32_t>(end - cp_start);
                a.width = m_.measure(s.substr(cp_start, end - cp_start), st);
                atoms.push_back(std::move(a));
                i = end;
                ++tab_col;
                fs.at_line_start = false;
                fs.any_visible = true;
                continue;
            }
            // Latin / non-CJK unbreakable run (break opportunity after '-').
            size_t end = i;
            while (end < s.size()) {
                const auto byte = static_cast<unsigned char>(s[end]);
                if (byte < 0x80) {
                    if (util::is_ascii_whitespace(static_cast<char>(byte)) || byte == '-') break;
                    ++end;
                    continue;
                }
                const size_t p0 = end;
                const uint32_t c2 = next_codepoint(s, end);
                if ((c2 < 128 && util::is_ascii_whitespace(static_cast<char>(c2))) ||
                    is_cjk_ideograph(c2)) {
                    end = p0;
                    break;
                }
            }
            Atom a;
            a.kind = AtomKind::kWord;
            a.source_box = id;
            a.inline_style_node = box.style_node;
                        a.source_offset = cp_start;
            a.text_len = static_cast<uint32_t>(end - cp_start);
            a.width = m_.measure(s.substr(cp_start, end - cp_start), st);
            atoms.push_back(std::move(a));
            i = end;
            ++tab_col;
            fs.at_line_start = false;
            fs.any_visible = true;
        }
    }

    void layout_atomic_inline_block(LayoutBoxId id, double available_width) {
        const auto& st = tree_.style_of(id);
        auto [pmin, pref] = intrinsic_block(id);
        const HorizontalSpec probe = resolve_block_horizontal(st, available_width, false, available_width);
        const double ml = st.margin.left.is_auto() ? 0.0 : st.margin.left.resolve(available_width, 0.0);
        const double mr = st.margin.right.is_auto() ? 0.0 : st.margin.right.resolve(available_width, 0.0);
        const double avail_content = std::max(0.0, available_width - probe.h_extras() - ml - mr);
        double content_w = std::min(std::max(pmin - probe.h_extras(), avail_content),
                                    pref - probe.h_extras());
        content_w = std::max(0.0, content_w);
        const HorizontalSpec hs =
            resolve_block_horizontal(st, available_width, true, available_width,
                                     content_w + probe.h_extras());
        const VerticalSpec vs = resolve_vertical(st, available_width);
        (void)layout_block_interior(id, ml, vs.margin_top, hs, vs, std::nullopt, 1);

        // CSS 2.2 §10.8.1: baseline of an inline-block is the baseline of its last
        // in-flow line box, or its bottom MARGIN edge if it has no line boxes.
        double last_baseline = -1.0;
        auto& stack = baseline_stack_;  // non-reentrant: runs after interior layout completes
        stack.assign(tree_[id].children.rbegin(), tree_[id].children.rend());
        while (!stack.empty()) {
            const LayoutBoxId cur = stack.back();
            stack.pop_back();
            if (tree_[cur].type == BoxType::kLineBox) {
                last_baseline = tree_[cur].border_box.y + tree_[cur].baseline;
            }
            for (auto it = tree_[cur].children.rbegin(); it != tree_[cur].children.rend(); ++it) {
                stack.push_back(*it);
            }
        }
        if (last_baseline >= 0.0) {
            tree_[id].baseline = last_baseline;  // relative to margin-box top at y=0
        } else {
            tree_[id].baseline = tree_[id].border_box.bottom() + vs.margin_bottom;
        }
    }

    struct LineItem {
        const Atom* atom = nullptr;
        double im_above = 0.0;        // uncorrected font-box metrics (pre vertical-align)
        double im_below = 0.0;
        double im_line_height = 0.0;
        double width = 0.0;           // includes left edge extras for kOpen, right for kClose
        double above = 0.0;           // baseline distance (later converted to top offset)
        double below = 0.0;
        int valign_mode = 0;          // 0=baseline, 1=top, 2=bottom
    };

    void resolve_valign(LineItem& item, const style::ComputedStyle& st, const InlineMetrics& strut) {
        double im_line_height = item.im_line_height;
        if (item.atom->kind == AtomKind::kAtomic) {
            const auto& ib = tree_[item.atom->source_box];
            const double h = ib.margin_box().height;
            item.above = ib.baseline;
            item.below = h - ib.baseline;
            im_line_height = compute_inline_metrics(
                                 m_, tree_.style_of(ib.parent ? ib.parent : item.atom->source_box))
                                 .line_height;
        }
        double shift_up = 0.0;
        const style::Size& va = st.vertical_align;
        const std::string& kw = st.vertical_align_keyword;
        if (kw.empty() && !va.is_auto()) {
            shift_up = va.resolve(im_line_height, 0.0);
            item.above += shift_up;
            item.below -= shift_up;
            return;
        }
        if (kw == "sub") {
            shift_up = -0.2 * st.font_size;
        } else if (kw == "super") {
            shift_up = 0.35 * st.font_size;
        } else if (kw == "middle") {
            // Align vertical midpoint to parent baseline + half x-height (§10.8.1).
            const double mid = (item.above - item.below) * 0.5;
            shift_up = strut.fm.x_height * 0.5 - mid;
        } else if (kw == "text-top") {
            shift_up = strut.fm.ascent - item.above;
        } else if (kw == "text-bottom") {
            shift_up = item.below - strut.fm.descent;
        } else if (kw == "top") {
            item.valign_mode = 1;
            return;
        } else if (kw == "bottom") {
            item.valign_mode = 2;
            return;
        }
        if (shift_up != 0.0) {
            item.above += shift_up;
            item.below -= shift_up;
        }
    }

    double layout_ifc(LayoutBoxId container_id, double content_x, double start_y,
                      double avail_width, std::optional<double> cb_height) {
        // Time only top-level IFCs so nested inline-block BFCs are not double counted.
        profile::PipelineProfile* prof = profile::active();
        const bool top_ifc = ifc_depth_ == 0;
        const auto t0 = (prof && top_ifc) ? profile::Clock::now() : profile::Clock::time_point{};
        ++ifc_depth_;
        const double result = layout_ifc_impl(container_id, content_x, start_y, avail_width, cb_height);
        --ifc_depth_;
        if (prof && top_ifc) prof->layout_ifc_ms += profile::ms_since(t0);
        return result;
    }

    double layout_ifc_impl(LayoutBoxId container_id, double content_x, double start_y,
                           double avail_width, std::optional<double> cb_height) {
        if (ifc_pool_.size() < static_cast<size_t>(ifc_depth_)) ifc_pool_.resize(ifc_depth_);
        IfcScratch& sc = ifc_pool_[static_cast<size_t>(ifc_depth_ - 1)];
        sc.atoms.clear();
        sc.inline_roots.clear();
        const style::StyleNodeId container_sid =
            tree_[container_id].style_node != style::kNullStyleNode
                ? tree_[container_id].style_node
                : styles_parent_node(container_id);
        const auto& cst = tree_.style_of(container_id);
        const InlineMetrics strut = cached_inline_metrics(container_sid, cst);
        (void)cb_height;  // inline text runs have no percentage-height dependencies
        const bool soft_wrap = allows_soft_wrap(cst.white_space);

        // Temporarily detach inline children: they are replaced by LineBox children
        // containing per-line fragments.
        sc.inline_roots = std::move(tree_[container_id].children);
        tree_[container_id].children.clear();
        const std::vector<LayoutBoxId>& inline_roots = sc.inline_roots;
        std::vector<Atom>& atoms = sc.atoms;

        FlatState fs;
        fs.space_style_node = tree_[container_id].style_node != style::kNullStyleNode
                                  ? tree_[container_id].style_node
                                  : styles_parent_node(container_id);
        for (LayoutBoxId r : inline_roots) flatten_inline(r, avail_width, atoms, fs);

        if (!fs.any_visible || atoms.empty()) {
            // Empty <p> or whitespace-only paragraph generates zero line boxes (§16.6.1).
            return 0.0;
        }

        // Precompute left/right horizontal edge sizes for inline elements; avail_width is
        // constant across an IFC, so memoize per source box for this IFC generation.
        ++edges_gen_;
        if (edges_gen_ == 0) {  // wrapped: reset stamps once per ~4B IFCs
            for (auto& e : edges_cache_) e.gen = 0;
            edges_gen_ = 1;
        }
        if (edges_cache_.size() < tree_.boxes().size()) edges_cache_.resize(tree_.boxes().size());
        const uint32_t gen = edges_gen_;
        auto inline_edges = [&](LayoutBoxId src) -> const std::pair<double, double>& {
            auto& slot = edges_cache_[src];
            if (slot.gen == gen) return slot.lr;
            const auto& st = tree_.style_of(src);
            const double l = st.margin.left.resolve(avail_width, 0.0) + st.border_width.left +
                             non_neg(st.padding.left.resolve(avail_width, 0.0));
            const double r = st.margin.right.resolve(avail_width, 0.0) + st.border_width.right +
                             non_neg(st.padding.right.resolve(avail_width, 0.0));
            slot.lr = {l, r};
            slot.gen = gen;
            return slot.lr;
        };
        auto atom_style_node = [&](const Atom& a) -> style::StyleNodeId {
            if (a.kind == AtomKind::kOpen || a.kind == AtomKind::kClose || a.kind == AtomKind::kAtomic) {
                return tree_[a.source_box].style_node;
            }
            return a.inline_style_node;
        };

        double y = start_y;
        size_t atom_idx = 0;
        while (atom_idx < atoms.size()) {
            sc.line.clear();
            sc.open_stack.clear();
            std::vector<LineItem>& line = sc.line;
            std::vector<int>& open_stack = sc.open_stack;  // indices in `line` of kOpen items
            double cur_w = 0.0;
            double trailing_spaces_w = 0.0;
            int breakable_spaces = 0;
            bool has_visible = false;
            bool forced_break = false;
            bool any_open_or_content = false;

            while (atom_idx < atoms.size()) {
                const Atom& a = atoms[atom_idx];
                if (a.kind == AtomKind::kBreak) {
                    ++atom_idx;
                    forced_break = true;
                    break;
                }
                double add_w = a.width;
                if (a.kind == AtomKind::kOpen) add_w = inline_edges(a.source_box).first;
                if (a.kind == AtomKind::kClose) {
                    // Only add closing right edges if this close terminates an inline
                    // opened on this line.
                    add_w = open_stack.empty() ? 0.0 : inline_edges(a.source_box).second;
                }

                const bool is_sp = a.kind == AtomKind::kSpace;
                // CSS 2.2 §16.6.1: inline boxes are assigned to lines BEFORE trailing
                // spaces are trimmed, so intervening spaces count toward line fit.
                const double effective_w = cur_w + add_w;
                if (soft_wrap && has_visible && !is_sp && effective_w > avail_width + 1e-6 &&
                    (cur_w - trailing_spaces_w) > 0.0) {
                    break;  // wrap before this atom (do not consume it)
                }

                LineItem li;
                li.atom = &a;
                li.width = add_w;
                if (a.kind == AtomKind::kWord || a.kind == AtomKind::kSpace) {
                    const auto& wst = tree_.styles()[a.inline_style_node].style;
                    const InlineMetrics& im = cached_inline_metrics(a.inline_style_node, wst);
                    li.im_above = im.above;
                    li.im_below = im.below;
                    li.im_line_height = im.line_height;
                    li.above = im.above;
                    li.below = im.below;
                    if (!is_baseline_valign(a.inline_style_node, wst)) {
                        resolve_valign(li, wst, strut);
                    }
                } else if (a.kind == AtomKind::kAtomic) {
                    resolve_valign(li, tree_.style_of(a.source_box), strut);
                } else {
                    const auto sid = atom_style_node(a);
                    const auto& est = sid ? tree_.styles()[sid].style : cst;
                    const InlineMetrics& im = cached_inline_metrics(sid, est);
                    // Fragment geometry uses its own font box, but non-replaced inline
                    // boxes do not stretch line height (§10.8.1 — excluded below).
                    li.im_above = im.above;
                    li.im_below = im.below;
                    li.im_line_height = im.line_height;
                    li.above = im.above;
                    li.below = im.below;
                }

                if (a.kind == AtomKind::kOpen) {
                    open_stack.push_back(static_cast<int>(line.size()));
                    any_open_or_content = true;
                } else if (a.kind == AtomKind::kClose) {
                    if (!open_stack.empty()) open_stack.pop_back();
                } else if (is_sp) {
                    trailing_spaces_w += add_w;
                    if (a.breakable) ++breakable_spaces;
                } else {
                    has_visible = true;
                    any_open_or_content = true;
                    trailing_spaces_w = 0.0;
                }
                cur_w += add_w;
                line.push_back(std::move(li));
                ++atom_idx;
            }

            // If line had ONLY open/close of empty inlines and no visible content, still
            // produces a strut-sized empty line box (e.g. <div><span></span></div>).
            if (line.empty() && !forced_break) break;

            // Strip trailing collapsible spaces at line end (§16.6.1).
            while (!line.empty() && line.back().atom->kind == AtomKind::kSpace &&
                   line.back().atom->breakable) {
                cur_w -= line.back().width;
                if (breakable_spaces > 0) --breakable_spaces;
                line.pop_back();
            }

            double baseline = strut.above;
            double below_max = strut.below;
            for (const auto& li : line) {
                if (li.valign_mode == 0 && li.atom->kind != AtomKind::kOpen &&
                    li.atom->kind != AtomKind::kClose) {
                    baseline = std::max(baseline, li.above);
                    below_max = std::max(below_max, li.below);
                }
            }
            double line_height = baseline + below_max;
            for (auto& li : line) {
                if (li.valign_mode == 1) {
                    line_height = std::max(line_height, li.above + li.below);
                } else if (li.valign_mode == 2) {
                    line_height = std::max(line_height, li.above + li.below);
                }
            }
            for (auto& li : line) {
                if (li.valign_mode == 1) {
                    li.above = 0.0;
                } else if (li.valign_mode == 2) {
                    li.above = line_height - (li.above + li.below);
                } else {
                    li.above = baseline - li.above;  // convert to top offset from line top
                }
            }

            // text-align (§16.2)
            double align_offset = 0.0;
            double extra_per_space = 0.0;
            const double free_space = avail_width - cur_w;
            const bool last_line = atom_idx >= atoms.size() || forced_break;
            switch (cst.text_align) {
                case style::TextAlign::kLeft: break;
                case style::TextAlign::kRight: align_offset = free_space; break;
                case style::TextAlign::kCenter: align_offset = free_space * 0.5; break;
                case style::TextAlign::kJustify:
                    if (!last_line && breakable_spaces > 0 && free_space > 0.0) {
                        extra_per_space = free_space / breakable_spaces;
                    }
                    break;
            }

            const LayoutBoxId line_id = tree_.new_box();
            tree_[line_id].type = BoxType::kLineBox;
            tree_[line_id].parent = container_id;
            tree_[line_id].baseline = baseline;
            tree_[line_id].border_box = Rect{content_x, y, avail_width, line_height};
            tree_[container_id].children.push_back(line_id);

            // Materialize per-line inline fragments & text/atomic boxes.
            sc.frags.clear();
            std::vector<OpenFrag>& frags = sc.frags;
            double x_cursor = content_x + align_offset;
            double max_text_right = content_x + align_offset;

            auto current_parent = [&]() -> LayoutBoxId {
                return frags.empty() ? line_id : frags.back().frag;
            };
            for (const auto& li : line) {
                const Atom& a = *li.atom;
                if (a.kind == AtomKind::kOpen) {
                    const auto& est = tree_.style_of(a.source_box);
                    const auto [l_extra, r_extra] = inline_edges(a.source_box);
                    (void)r_extra;
                    const LayoutBoxId parent_id = current_parent();
                    const auto src_style_node = tree_[a.source_box].style_node;
                    const auto src_dom_node = tree_[a.source_box].dom_node;
                    const auto src_tag = tree_[a.source_box].tag;
                    const LayoutBoxId fid = tree_.new_box();
                    auto& fb = tree_[fid];
                    fb.type = BoxType::kInline;
                    fb.parent = parent_id;
                    fb.style_node = src_style_node;
                    fb.dom_node = src_dom_node;
                    fb.tag = src_tag;
                    fb.margin.left = est.margin.left.resolve(avail_width, 0.0);
                    fb.border.left = est.border_width.left;
                    fb.padding.left = non_neg(est.padding.left.resolve(avail_width, 0.0));
                    fb.border.top = fb.border.bottom = est.border_width.top;
                    fb.padding.top = non_neg(est.padding.top.resolve(avail_width, 0.0));
                    fb.padding.bottom = non_neg(est.padding.bottom.resolve(avail_width, 0.0));
                    const double frag_y = y + li.above;
                    fb.border_box = Rect{x_cursor, frag_y, l_extra, li.im_line_height};
                    fb.baseline = baseline - li.above;
                    tree_[parent_id].children.push_back(fid);
                    frags.push_back({a.source_box, fid, x_cursor});
                    x_cursor += li.width;
                    continue;
                }
                if (a.kind == AtomKind::kClose) {
                    if (!frags.empty() && frags.back().source == a.source_box) {
                        const OpenFrag of = frags.back();
                        frags.pop_back();
                        const auto& est = tree_.style_of(a.source_box);
                        auto& fb = tree_[of.frag];
                        fb.margin.right = est.margin.right.resolve(avail_width, 0.0);
                        fb.border.right = est.border_width.right;
                        fb.padding.right = non_neg(est.padding.right.resolve(avail_width, 0.0));
                        const double r_extra = fb.margin.right + fb.border.right + fb.padding.right;
                        x_cursor += r_extra;
                        fb.border_box.width = (x_cursor - of.start_x) - fb.margin.left - fb.margin.right;
                    }
                    continue;
                }
                if (a.kind == AtomKind::kAtomic) {
                    const LayoutBoxId ib = a.source_box;
                    const double new_x = x_cursor + tree_[ib].margin.left;
                    const double new_y = y + li.above + tree_[ib].margin.top;
                    shift_subtree(ib, new_x - tree_[ib].border_box.x, new_y - tree_[ib].border_box.y);
                    tree_[ib].parent = current_parent();
                    tree_[tree_[ib].parent].children.push_back(ib);
                    x_cursor += li.width;
                    max_text_right = std::max(max_text_right, x_cursor);
                    continue;
                }
                // Word or preserved space
                const LayoutBoxId parent_id = current_parent();
                const auto dom_id = a.source_box ? tree_[a.source_box].dom_node : dom::kNullNode;
                const LayoutBoxId tid = tree_.new_box();
                auto& tb = tree_[tid];
                tb.type = BoxType::kText;
                tb.parent = parent_id;
                tb.style_node = a.inline_style_node;
                tb.dom_node = dom_id;
                tb.text = atom_text(a);
                tb.source_offset = a.source_offset;
                tb.baseline = baseline - li.above;
                const double h = li.im_above + li.im_below;
                tb.border_box = Rect{x_cursor, y + li.above, a.width, h};
                tree_[parent_id].children.push_back(tid);
                x_cursor += a.width;
                if (a.kind == AtomKind::kSpace && a.breakable && extra_per_space > 0.0) {
                    tb.border_box.width += extra_per_space;  // selection rect covers justification
                    x_cursor += extra_per_space;
                }
                max_text_right = std::max(max_text_right, x_cursor);
            }
            // Close inline fragments still open at line wrap: no right border/padding
            // on non-final fragments (CSS 2.2 §9.4.2 / box-decoration-break: slice).
            for (auto it = frags.rbegin(); it != frags.rend(); ++it) {
                auto& fb = tree_[it->frag];
                fb.border_box.width = std::max(0.0, (max_text_right - it->start_x) - fb.margin.left);
            }
            (void)any_open_or_content;
            y += line_height;
        }
        return y - start_y;
    }

    style::StyleNodeId styles_parent_node(LayoutBoxId id) const {
        for (LayoutBoxId cur = id; cur; cur = tree_[cur].parent) {
            if (tree_[cur].style_node) return tree_[cur].style_node;
        }
        return tree_.styles().root();
    }

    void place_list_marker(LayoutBoxId li_id, int ordinal) {
        const LayoutBox& box = tree_[li_id];  // all reads complete before add_box below
        const auto& st = tree_.style_of(li_id);
        // 1-based ordinal among preceding list-item siblings, accumulated in O(1) by the
        // parent block's flow loop instead of rescanning all preceding siblings per item.
        std::string label;
        switch (st.list_style_type) {
            case style::ListStyleType::kDisc: label = "\xE2\x80\xA2 "; break;    // •
            case style::ListStyleType::kCircle: label = "\xE2\x97\xA6 "; break;  // ◦
            case style::ListStyleType::kSquare: label = "\xE2\x96\xAA "; break;  // ▪
            case style::ListStyleType::kDecimal: label = std::to_string(ordinal) + ". "; break;
            case style::ListStyleType::kDecimalLeadingZero: {
                char buf[24];
                std::snprintf(buf, sizeof(buf), "%02d. ", ordinal);
                label = buf;
                break;
            }
            case style::ListStyleType::kLowerRoman: label = to_roman(ordinal, false) + ". "; break;
            case style::ListStyleType::kUpperRoman: label = to_roman(ordinal, true) + ". "; break;
            case style::ListStyleType::kLowerAlpha: label = to_alpha(ordinal, false) + ". "; break;
            case style::ListStyleType::kUpperAlpha: label = to_alpha(ordinal, true) + ". "; break;
            case style::ListStyleType::kNone: return;
        }

        // Find first line box inside this list item.
        LayoutBoxId first_line = kNullBox;
        auto& stack = marker_stack_;  // non-reentrant: runs after li children complete
        stack.assign(box.children.rbegin(), box.children.rend());
        while (!stack.empty() && !first_line) {
            const LayoutBoxId cur = stack.back();
            stack.pop_back();
            if (tree_[cur].type == BoxType::kLineBox) {
                first_line = cur;
                break;
            }
            for (auto it = tree_[cur].children.rbegin(); it != tree_[cur].children.rend(); ++it) {
                stack.push_back(*it);
            }
        }
        const InlineMetrics im = compute_inline_metrics(m_, st);
        const double content_x = box.content_box().x;
        double line_y = box.content_box().y;
        double baseline = im.above;
        if (first_line) {
            line_y = tree_[first_line].border_box.y;
            baseline = tree_[first_line].baseline;
        }
        const double w = m_.measure(label, st);
        const LayoutBoxId mid = tree_.new_box();
        auto& mb = tree_[mid];
        mb.type = BoxType::kListMarker;
        mb.parent = li_id;
        mb.style_node = box.style_node;
        mb.dom_node = box.dom_node;
        mb.text = std::move(label);
        mb.baseline = baseline;
        // Outside marker hangs into <ul>/<ol>'s padding-left (CSS 2.2 §12.5.1 simplified).
        mb.border_box = Rect{content_x - w - st.font_size * 0.25, line_y, w, im.above + im.below};
        tree_[li_id].children.push_back(mid);
    }

    struct TextCacheEntry {
        InlineMetrics im{};
        double space_width = 0.0;
        bool has_im = false;
        bool has_space = false;
        bool baseline_valign = true;
    };
    struct OpenFrag {
        LayoutBoxId source;
        LayoutBoxId frag;
        double start_x;
    };
    struct IfcScratch {
        std::vector<Atom> atoms;
        std::vector<LayoutBoxId> inline_roots;
        std::vector<LineItem> line;
        std::vector<int> open_stack;
        std::vector<OpenFrag> frags;
    };
    struct EdgesCacheEntry {
        std::pair<double, double> lr{0.0, 0.0};
        uint32_t gen = 0;
    };

    LayoutTree& tree_;
    const TextMeasurer& m_;
    LayoutOptions opts_;
    mutable std::vector<TextCacheEntry> text_cache_;
    mutable InlineMetrics scratch_im_{};
    std::vector<EdgesCacheEntry> edges_cache_;
    uint32_t edges_gen_ = 0;
    int ifc_depth_ = 0;
    std::deque<IfcScratch> ifc_pool_;  // stable refs across nested inline-block IFC resize
    std::vector<LayoutBoxId> shift_stack_;
    std::vector<LayoutBoxId> baseline_stack_;
    std::vector<LayoutBoxId> marker_stack_;
};

}  // namespace

void layout_tree(LayoutTree& tree, const TextMeasurer& measurer, const LayoutOptions& opts) {
    // Grow only if a caller built an unusually fragmented box tree without reserving.
    tree.reserve(tree.boxes().size() + tree.styles().nodes().size() * 2);
    LayoutEngine engine(tree, measurer, opts);
    engine.run();
}

LayoutTree build_and_layout(const style::StyleTree& styles, const TextMeasurer& measurer,
                            const LayoutOptions& opts) {
    LayoutTree tree(styles);
    build_and_layout_into(styles, measurer, tree, opts);
    return tree;
}

void build_and_layout_into(const style::StyleTree& styles, const TextMeasurer& measurer,
                           LayoutTree& out, const LayoutOptions& opts) {
    out.reset(styles);
    // Box tree (~3.5x style nodes) + line boxes & per-line fragments (~5.7x total):
    // reserve once up front so neither box-tree build nor IFC fragment emission moves boxes.
    out.reserve(styles.nodes().size() * 6);
    bool built = false;
    {
        profile::ScopedTimer timer(&profile::PipelineProfile::layout_box_tree_ms);
        built = static_cast<bool>(build_box_tree(styles, out));
    }
    if (built) {
        layout_tree(out, measurer, opts);
    }
}

}  // namespace toy::layout

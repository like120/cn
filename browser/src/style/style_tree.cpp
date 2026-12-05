#include "toy/style/style_tree.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <sstream>
#include <unordered_set>

#include "toy/css/tokenizer.hpp"
#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::style {

namespace {

constexpr size_t kPropCount = static_cast<size_t>(css::PropertyId::kCount);

// Origin tiers in ascending priority (CSS 2.2 §6.4.1 / CSS Cascade 4 §6.4):
//   0: UA normal
//   1: author presentational hints (HTML §14.3: below all author style rules)
//   2: author normal (stylesheet & inline style attribute)
//   3: author !important (stylesheet & inline style attribute)
//   4: UA !important
// Within a tier: inline_style > (not inline) > specificity > source_order.
struct Candidate {
    int origin = -1;
    bool inline_style = false;
    css::Specificity specificity{};
    uint64_t order = 0;
    const css::Declaration* decl = nullptr;  // non-owning: outlives compute_element_style

    bool beats(const Candidate& other) const {
        if (origin != other.origin) return origin > other.origin;
        if (inline_style != other.inline_style) return inline_style > other.inline_style;
        if (specificity != other.specificity) return specificity > other.specificity;
        return order >= other.order;
    }
};

using CustomMap = CustomPropertyMap;

bool contains_var(const css::CssValue& v) {
    if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
        if (fn->name == "var") return true;
        if (fn->raw_text.find("var(") != std::string::npos) return true;
        for (const auto& a : fn->args) {
            if (contains_var(a)) return true;
        }
    }
    if (const auto* list = css::get_if<css::ListValue>(&v)) {
        for (const auto& item : list->items) {
            if (contains_var(item)) return true;
        }
    }
    return false;
}

// CSS Custom Properties Level 1 §3: substitutes var(--name[, fallback]) up to
// depth 16; cyclic or missing-without-fallback makes the property invalid at
// computed-value time (returns nullopt -> caller applies `unset`).
std::optional<css::CssValue> substitute_vars(const css::CssValue& v, const CustomMap& custom,
                                             int depth) {
    if (depth > 16) return std::nullopt;
    if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
        if (fn->name == "var") {
            css::CssTokenizer tz(fn->raw_text);
            auto first = tz.next();
            while (first.kind == css::CssTokenKind::kWhitespace) first = tz.next();
            if (first.kind != css::CssTokenKind::kIdent || !first.value.starts_with("--")) {
                return std::nullopt;
            }
            auto it = custom.find(first.value);
            if (it != custom.end()) {
                // CSS Custom Properties §3.1/§3.2: a defined-but-invalid (cyclic or
                // `initial`) variable is guaranteed-invalid: fallback is NOT used;
                // the referencing declaration becomes invalid at computed-value time.
                if (css::is_css_keyword(it->second, "__guaranteed_invalid__")) return std::nullopt;
                return substitute_vars(it->second, custom, depth + 1);
            }
            // Look for top-level comma separating fallback.
            int nesting = 0;
            while (true) {
                auto t = tz.next();
                if (t.kind == css::CssTokenKind::kEof) break;
                if (t.kind == css::CssTokenKind::kLeftParen || t.kind == css::CssTokenKind::kFunction ||
                    t.kind == css::CssTokenKind::kLeftBracket) {
                    ++nesting;
                } else if (t.kind == css::CssTokenKind::kRightParen ||
                           t.kind == css::CssTokenKind::kRightBracket) {
                    --nesting;
                } else if (t.kind == css::CssTokenKind::kComma && nesting == 0) {
                    std::vector<css::CssToken> rest;
                    for (auto r = tz.next(); r.kind != css::CssTokenKind::kEof; r = tz.next()) {
                        rest.push_back(r);
                    }
                    auto fallback = css::tokens_to_value(rest);
                    if (!fallback) return std::nullopt;
                    return substitute_vars(*fallback, custom, depth + 1);
                }
            }
            return std::nullopt;
        }
        css::FunctionValue out = *fn;
        for (auto& a : out.args) {
            auto sub = substitute_vars(a, custom, depth + 1);
            if (!sub) return std::nullopt;
            a = std::move(*sub);
        }
        if (!out.args.empty()) return css::CssValue{std::move(out)};
        // Functions stored as raw_text (calc(), etc.): rewrite var(...) in raw
        // source text with balanced-paren scanning, then re-parse value tokens.
        std::string rebuilt;
        css::CssTokenizer tz(fn->raw_text);
        for (auto t = tz.next(); t.kind != css::CssTokenKind::kEof; t = tz.next()) {
            if (t.kind == css::CssTokenKind::kFunction && util::ascii_iequals(t.value, "var")) {
                int level = 1;
                std::string inner;
                for (auto u = tz.next(); u.kind != css::CssTokenKind::kEof; u = tz.next()) {
                    if (u.kind == css::CssTokenKind::kLeftParen ||
                        u.kind == css::CssTokenKind::kFunction) {
                        ++level;
                    } else if (u.kind == css::CssTokenKind::kRightParen) {
                        if (--level == 0) break;
                    }
                    if (u.kind == css::CssTokenKind::kWhitespace) inner += ' ';
                    else if (u.kind == css::CssTokenKind::kNumber) {
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "%.6g", u.number);
                        inner += buf;
                    } else if (u.kind == css::CssTokenKind::kPercentage) {
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "%.6g%%", u.number);
                        inner += buf;
                    } else if (u.kind == css::CssTokenKind::kDimension) {
                        char buf[32];
                        std::snprintf(buf, sizeof(buf), "%.6g", u.number);
                        inner += buf;
                        inner += u.value;
                    } else {
                        inner += u.value;
                    }
                }
                if (level != 0) return std::nullopt;
                auto sub = substitute_vars(
                    css::CssValue{css::FunctionValue{"var", {}, inner}}, custom, depth + 1);
                if (!sub) return std::nullopt;
                rebuilt += css::value_to_string(*sub);
                rebuilt += ' ';
            } else if (t.kind == css::CssTokenKind::kWhitespace) {
                rebuilt += ' ';
            } else if (t.kind == css::CssTokenKind::kNumber) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.6g", t.number);
                rebuilt += buf;
            } else if (t.kind == css::CssTokenKind::kPercentage) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.6g%%", t.number);
                rebuilt += buf;
            } else if (t.kind == css::CssTokenKind::kDimension) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.6g", t.number);
                rebuilt += buf;
                rebuilt += t.value;
            } else if (t.kind == css::CssTokenKind::kLeftParen) {
                rebuilt += '(';
            } else if (t.kind == css::CssTokenKind::kRightParen) {
                rebuilt += ')';
            } else if (t.kind == css::CssTokenKind::kHash) {
                rebuilt += '#';
                rebuilt += t.value;
            } else {
                rebuilt += t.value;
            }
        }
        std::vector<css::CssToken> reparsed_toks;
        css::CssTokenizer re_tz(std::string(fn->name) + "(" + rebuilt + ")");
        for (auto r = re_tz.next(); r.kind != css::CssTokenKind::kEof; r = re_tz.next()) {
            reparsed_toks.push_back(r);
        }
        auto parsed = css::tokens_to_value(reparsed_toks);
        if (!parsed) return std::nullopt;
        return *parsed;
    }
    if (const auto* list = css::get_if<css::ListValue>(&v)) {
        css::ListValue out;
        out.comma_separated = list->comma_separated;
        for (const auto& item : list->items) {
            auto sub = substitute_vars(item, custom, depth + 1);
            if (!sub) return std::nullopt;
            out.items.push_back(std::move(*sub));
        }
        return css::CssValue{std::move(out)};
    }
    return v;
}

struct UnitContext {
    double em_base = 16.0;   // element's own font-size (parent's when resolving font-size)
    double rem_base = 16.0;  // root element's computed font-size
    const StyleContext* ctx = nullptr;
};

std::optional<double> length_to_px(const css::Length& len, const UnitContext& uc) {
    using U = css::LengthUnit;
    switch (len.unit) {
        case U::kPx: return len.value;
        case U::kEm: return len.value * uc.em_base;
        case U::kRem: return len.value * uc.rem_base;
        case U::kPt: return len.value * (96.0 / 72.0);
        case U::kPc: return len.value * 16.0;
        case U::kIn: return len.value * 96.0;
        case U::kCm: return len.value * (96.0 / 2.54);
        case U::kMm: return len.value * (96.0 / 25.4);
        case U::kVw:
            if (!uc.ctx) return std::nullopt;
            return len.value * uc.ctx->viewport_width / 100.0;
        case U::kVh:
            if (!uc.ctx) return std::nullopt;
            return len.value * uc.ctx->viewport_height / 100.0;
        case U::kVmin:
            if (!uc.ctx) return std::nullopt;
            return len.value * std::min(uc.ctx->viewport_width, uc.ctx->viewport_height) / 100.0;
        case U::kVmax:
            if (!uc.ctx) return std::nullopt;
            return len.value * std::max(uc.ctx->viewport_width, uc.ctx->viewport_height) / 100.0;
    }
    return std::nullopt;
}

// Absolutizes em/rem/v* inside a raw calc() expression so layout only needs px + %.
std::string absolutize_calc_units(std::string_view raw, const UnitContext& uc) {
    css::CssTokenizer tz(raw);
    std::string out;
    for (auto t = tz.next(); t.kind != css::CssTokenKind::kEof; t = tz.next()) {
        char buf[64];
        if (t.kind == css::CssTokenKind::kDimension) {
            const auto unit = css::parse_length_unit(t.value);
            const auto px = unit ? length_to_px(css::Length{t.number, *unit}, uc) : std::nullopt;
            if (px) {
                std::snprintf(buf, sizeof(buf), "%.6gpx", *px);
                out += buf;
                continue;
            }
        }
        if (t.kind == css::CssTokenKind::kNumber) {
            std::snprintf(buf, sizeof(buf), "%.6g", t.number);
            out += buf;
        } else if (t.kind == css::CssTokenKind::kPercentage) {
            std::snprintf(buf, sizeof(buf), "%.6g%%", t.number);
            out += buf;
        } else if (t.kind == css::CssTokenKind::kDimension) {
            std::snprintf(buf, sizeof(buf), "%.6g", t.number);
            out += buf;
            out += t.value;
        } else if (t.kind == css::CssTokenKind::kWhitespace) {
            out += ' ';
        } else if (t.kind == css::CssTokenKind::kDelim || t.kind == css::CssTokenKind::kLeftParen ||
                   t.kind == css::CssTokenKind::kRightParen) {
            out += t.value.empty() ? std::string(1, t.kind == css::CssTokenKind::kLeftParen ? '(' : ')')
                                   : t.value;
        } else {
            out += t.value;
        }
    }
    return out;
}

Size to_size(const css::CssValue& v, bool allow_auto, bool allow_none, const UnitContext& uc) {
    if (const auto* kw = css::get_if<css::Keyword>(&v)) {
        if (kw->name == "auto" && allow_auto) return Size::auto_();
        if (kw->name == "none" && allow_none) return Size::none();
    }
    if (const auto* num = css::get_if<css::Number>(&v)) {
        if (num->value == 0.0) return Size::px(0.0);
    }
    if (const auto* len = css::get_if<css::Length>(&v)) {
        if (auto px = length_to_px(*len, uc)) return Size::px(*px);
    }
    if (const auto* pct = css::get_if<css::Percentage>(&v)) {
        return Size::percent(pct->value);
    }
    if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
        if (fn->name == "calc") return Size::calc(absolutize_calc_units(fn->raw_text, uc));
    }
    return allow_auto ? Size::auto_() : Size::px(0.0);
}

Display to_display(std::string_view kw) {
    if (kw == "none") return Display::kNone;
    if (kw == "inline") return Display::kInline;
    if (kw == "inline-block" || kw == "inline-flex" || kw == "inline-grid" ||
        kw == "inline-table") {
        return Display::kInlineBlock;  // simplified flex/grid/table to block-like
    }
    if (kw == "list-item") return Display::kListItem;
    return Display::kBlock;
}

std::optional<BorderStyle> to_border_style(std::string_view kw) {
    if (kw == "none") return BorderStyle::kNone;
    if (kw == "hidden") return BorderStyle::kHidden;
    if (kw == "solid") return BorderStyle::kSolid;
    if (kw == "dashed") return BorderStyle::kDashed;
    if (kw == "dotted") return BorderStyle::kDotted;
    if (kw == "double") return BorderStyle::kDouble;
    if (kw == "groove") return BorderStyle::kGroove;
    if (kw == "ridge") return BorderStyle::kRidge;
    if (kw == "inset") return BorderStyle::kInset;
    if (kw == "outset") return BorderStyle::kOutset;
    return std::nullopt;
}

css::Color to_color(const css::CssValue& v, css::Color current_color, css::Color fallback) {
    if (css::is_css_keyword(v, "currentcolor")) return current_color;
    if (auto c = css::resolve_concrete_color(v)) return *c;
    return fallback;
}

// HTML presentational hints (HTML Standard §14.3 / CSS2.2 §6.4.4).
void collect_presentational_hints(const dom::Document& doc, dom::NodeId el,
                                  std::vector<css::Declaration>& out) {
    const std::string_view tag = doc.tag_name(el);
    const auto* el_data = doc.as_element(el);
    // Every hint except <center> requires at least one HTML attribute.
    if (!el_data || (el_data->attributes.empty() && tag != "center")) return;
    auto add = [&](std::string_view prop, std::string_view val) {
        auto decls = css::parse_inline_style(std::string(prop) + ": " + std::string(val));
        for (auto& d : decls) out.push_back(std::move(d));
    };
    if (auto bgcolor = doc.get_attribute(el, "bgcolor")) {
        if (auto c = css::parse_hex_color(*bgcolor)) {
            out.push_back({css::PropertyId::kBackgroundColor, {}, css::CssValue{*c}, false});
        } else if (auto c = css::parse_named_color(*bgcolor)) {
            out.push_back({css::PropertyId::kBackgroundColor, {}, css::CssValue{*c}, false});
        }
    }
    if (tag == "body") {
        if (auto text = doc.get_attribute(el, "text")) {
            if (auto c = css::parse_hex_color(*text)) {
                out.push_back({css::PropertyId::kColor, {}, css::CssValue{*c}, false});
            } else if (auto c = css::parse_named_color(*text)) {
                out.push_back({css::PropertyId::kColor, {}, css::CssValue{*c}, false});
            }
        }
    }
    if (tag == "font") {
        if (auto col = doc.get_attribute(el, "color")) {
            if (auto c = css::parse_hex_color(*col)) {
                out.push_back({css::PropertyId::kColor, {}, css::CssValue{*c}, false});
            } else if (auto c = css::parse_named_color(*col)) {
                out.push_back({css::PropertyId::kColor, {}, css::CssValue{*c}, false});
            }
        }
    }
    if (auto align = doc.get_attribute(el, "align")) {
        const std::string a = util::to_ascii_lower(util::trim_ascii_whitespace(*align));
        if (tag != "img" && tag != "table" && tag != "hr" &&
            (a == "left" || a == "right" || a == "center" || a == "justify")) {
            if (a == "center") add("text-align", "center");
            else if (a == "right") add("text-align", "right");
            else if (a == "justify") add("text-align", "justify");
            else add("text-align", "left");
        }
    }
    if (tag == "center") add("text-align", "center");

    if (tag == "img" || tag == "hr" || tag == "table" || tag == "td" || tag == "th" ||
        tag == "canvas" || tag == "iframe") {
        for (auto [attr, prop] : {std::pair{"width", css::PropertyId::kWidth},
                                  {"height", css::PropertyId::kHeight}}) {
            if (auto raw = doc.get_attribute(el, attr)) {
                const auto trimmed = util::trim_ascii_whitespace(*raw);
                if (trimmed.empty()) continue;
                if (trimmed.back() == '%') {
                    add(css::spec_of(prop).name, trimmed);
                } else {
                    bool digits = std::all_of(trimmed.begin(), trimmed.end(), util::is_ascii_digit);
                    if (digits) add(css::spec_of(prop).name, std::string(trimmed) + "px");
                }
            }
        }
    }
}

// CSS-wide keyword resolution (CSS Values 3 §3.2 / Cascade 4 §4).
css::CssValue resolve_global(css::PropertyId id, const css::CssValue& v,
                             const std::optional<css::CssValue>& parent_cascaded,
                             const std::optional<css::CssValue>& ua_value) {
    const auto* kw = css::get_if<css::Keyword>(&v);
    if (!kw) return v;
    const bool inherited = css::spec_of(id).inherited;
    if (kw->name == "inherit" || (kw->name == "unset" && inherited)) {
        if (parent_cascaded) return *parent_cascaded;
        return initial_value(id);
    }
    if (kw->name == "revert") {
        if (ua_value && !css::is_global_keyword(*ua_value)) return *ua_value;
        // No UA declaration: revert behaves as unset (Cascade 4 §4.3).
        if (inherited && parent_cascaded) return *parent_cascaded;
        return initial_value(id);
    }
    if (kw->name == "initial" || kw->name == "unset") {
        return initial_value(id);
    }
    return v;
}

// Resolves parent computed value back into a representative CssValue when a
// child says `inherit`, so keyword semantics like `currentcolor` stay accurate.
css::CssValue inherited_cascaded(css::PropertyId id, const ComputedStyle& p) {
    using P = css::PropertyId;
    using css::Color;
    using css::Keyword;
    using css::Length;
    using css::LengthUnit;
    using css::Number;
    using css::Percentage;
    auto from_size = [](const Size& s) -> css::CssValue {
        if (s.kind == Size::Kind::kAuto) return Keyword{"auto"};
        if (s.kind == Size::Kind::kNone) return Keyword{"none"};
        if (s.kind == Size::Kind::kPercent) return Percentage{s.value};
        if (s.kind == Size::Kind::kCalc) return css::FunctionValue{"calc", {}, s.calc_expr};
        return Length{s.value, LengthUnit::kPx};
    };
    switch (id) {
        case P::kColor: return p.color;
        case P::kFontSize: return Length{p.font_size, LengthUnit::kPx};
        case P::kFontFamily: {
            css::ListValue lv;
            lv.comma_separated = true;
            for (const auto& f : p.font_families) lv.items.emplace_back(css::StringValue{f});
            return lv;
        }
        case P::kFontWeight: return Number{static_cast<double>(p.font_weight)};
        case P::kFontStyle:
            return Keyword{p.font_style == FontStyle::kNormal    ? "normal"
                           : p.font_style == FontStyle::kOblique ? "oblique"
                                                                 : "italic"};
        case P::kLineHeight:
            if (p.line_height.kind == LineHeight::Kind::kNormal) return Keyword{"normal"};
            if (p.line_height.kind == LineHeight::Kind::kPx) return Length{p.line_height.value, LengthUnit::kPx};
            return Number{p.line_height.value};
        case P::kTextAlign: {
            static constexpr const char* kNames[] = {"left", "right", "center", "justify"};
            return Keyword{kNames[static_cast<int>(p.text_align)]};
        }
        case P::kWhiteSpace: {
            static constexpr const char* kNames[] = {"normal", "pre", "nowrap", "pre-wrap", "pre-line"};
            return Keyword{kNames[static_cast<int>(p.white_space)]};
        }
        case P::kVisibility:
            return Keyword{p.visibility == Visibility::kVisible ? "visible" : "hidden"};
        case P::kListStyleType: {
            static constexpr const char* kNames[] = {
                "disc", "circle", "square", "decimal", "decimal-leading-zero",
                "lower-roman", "upper-roman", "lower-alpha", "upper-alpha", "none"};
            return Keyword{kNames[static_cast<int>(p.list_style_type)]};
        }
        // Non-inherited properties still need parent lookup when explicitly set to `inherit`.
        case P::kBackgroundColor: return p.background_color;
        case P::kDisplay: {
            static constexpr const char* kNames[] = {"block", "inline", "inline-block", "list-item", "none"};
            return Keyword{kNames[static_cast<int>(p.display)]};
        }
        case P::kWidth: return from_size(p.width);
        case P::kHeight: return from_size(p.height);
        case P::kMinWidth: return from_size(p.min_width);
        case P::kMaxWidth: return from_size(p.max_width);
        case P::kMinHeight: return from_size(p.min_height);
        case P::kMaxHeight: return from_size(p.max_height);
        case P::kMarginTop: return from_size(p.margin.top);
        case P::kMarginRight: return from_size(p.margin.right);
        case P::kMarginBottom: return from_size(p.margin.bottom);
        case P::kMarginLeft: return from_size(p.margin.left);
        case P::kPaddingTop: return from_size(p.padding.top);
        case P::kPaddingRight: return from_size(p.padding.right);
        case P::kPaddingBottom: return from_size(p.padding.bottom);
        case P::kPaddingLeft: return from_size(p.padding.left);
        case P::kBorderTopWidth: return Length{p.border_width.top, LengthUnit::kPx};
        case P::kBorderRightWidth: return Length{p.border_width.right, LengthUnit::kPx};
        case P::kBorderBottomWidth: return Length{p.border_width.bottom, LengthUnit::kPx};
        case P::kBorderLeftWidth: return Length{p.border_width.left, LengthUnit::kPx};
        case P::kBorderTopColor: return p.border_color.top;
        case P::kBorderRightColor: return p.border_color.right;
        case P::kBorderBottomColor: return p.border_color.bottom;
        case P::kBorderLeftColor: return p.border_color.left;
        case P::kBorderTopStyle:
        case P::kBorderRightStyle:
        case P::kBorderBottomStyle:
        case P::kBorderLeftStyle: {
            BorderStyle st = id == P::kBorderTopStyle ? p.border_style.top
                             : id == P::kBorderRightStyle ? p.border_style.right
                             : id == P::kBorderBottomStyle ? p.border_style.bottom
                                                           : p.border_style.left;
            static constexpr const char* kNames[] = {"none", "hidden", "solid", "dashed", "dotted",
                                                     "double", "groove", "ridge", "inset", "outset"};
            return Keyword{kNames[static_cast<int>(st)]};
        }
        case P::kBoxSizing:
            return Keyword{p.box_sizing == BoxSizing::kBorderBox ? "border-box" : "content-box"};
        case P::kOpacity: return Number{p.opacity};
        case P::kVerticalAlign:
            if (!p.vertical_align_keyword.empty()) return Keyword{p.vertical_align_keyword};
            return from_size(p.vertical_align);
        case P::kTextDecorationLine: {
            if (p.text_decoration == kDecoNone) return Keyword{"none"};
            css::ListValue lv;
            if (p.text_decoration & kDecoUnderline) lv.items.emplace_back(Keyword{"underline"});
            if (p.text_decoration & kDecoOverline) lv.items.emplace_back(Keyword{"overline"});
            if (p.text_decoration & kDecoLineThrough) lv.items.emplace_back(Keyword{"line-through"});
            return lv;
        }
        case P::kInvalid:
        case P::kCustomProperty:
        case P::kCount: return initial_value(id);
    }
    return initial_value(id);
}

}  // namespace

const css::Stylesheet& ua_stylesheet() {
    static const css::Stylesheet sheet = css::parse_css(R"CSS(
html, address, blockquote, body, dd, div, dl, dt, fieldset, figure, form,
h1, h2, h3, h4, h5, h6, hr, ol, p, pre, ul,
article, aside, details, figcaption, footer, header, hgroup, main, nav, section,
center, table, tbody, thead, tfoot, tr, td, th, caption { display: block; }

head, title, base, link, meta, style, script, noscript, template { display: none; }
[hidden] { display: none; }
li { display: list-item; }

html { color: black; }
body { margin: 8px; }

p, dl, ol, ul, blockquote, pre, fieldset, figure { margin-top: 1em; margin-bottom: 1em; }
ul, ol, dd { padding-left: 40px; }
dd { padding-left: 0; margin-left: 40px; }
blockquote { margin-left: 40px; margin-right: 40px; }
ul { list-style-type: disc; }
ol { list-style-type: decimal; }

h1 { display: block; font-size: 2em; margin: 0.67em 0; font-weight: bold; }
h2 { display: block; font-size: 1.5em; margin: 0.83em 0; font-weight: bold; }
h3 { display: block; font-size: 1.17em; margin: 1em 0; font-weight: bold; }
h4 { display: block; font-size: 1em; margin: 1.33em 0; font-weight: bold; }
h5 { display: block; font-size: 0.83em; margin: 1.67em 0; font-weight: bold; }
h6 { display: block; font-size: 0.67em; margin: 2.33em 0; font-weight: bold; }

b, strong { font-weight: bolder; }
i, em, cite, dfn, var { font-style: italic; }
u, ins { text-decoration: underline; }
s, strike, del { text-decoration: line-through; }
small { font-size: smaller; }
big { font-size: larger; }

a[href] { color: #0000ee; text-decoration: underline; cursor: pointer; }
code, kbd, pre, samp, tt { font-family: "DejaVu Sans Mono", monospace; }
pre { white-space: pre; }

hr { border-style: inset; border-width: 1px; margin: 0.5em auto; }
th { font-weight: bold; text-align: center; }
td, th { padding: 1px; }

button, input, select, textarea { display: inline-block; font-family: "DejaVu Sans", sans-serif; }
button { padding: 2px 8px; border: 1px solid #767676; background-color: #efefef; text-align: center; }
input[type="checkbox"], input[type="radio"] { width: 13px; height: 13px; }
img, br, hr, input { vertical-align: baseline; }
)CSS",
                                                              "ua://default");
    return sheet;
}

StyleNodeId StyleTree::add_node(const StyleNode& node) {
    const auto id = static_cast<StyleNodeId>(nodes_.size());
    nodes_.push_back(node);
    nodes_.back().id = id;
    if (node.dom_node) by_dom_[node.dom_node.index] = id;
    return id;
}

StyleNodeId StyleTree::add_node(StyleNode&& node) {
    const auto id = static_cast<StyleNodeId>(nodes_.size());
    const auto dom_id = node.dom_node;
    node.id = id;
    nodes_.push_back(std::move(node));
    if (dom_id) by_dom_[dom_id.index] = id;
    return id;
}

StyleNodeId StyleTree::style_node_for(dom::NodeId dom_id) const {
    const auto it = by_dom_.find(dom_id.index);
    return it == by_dom_.end() ? kNullStyleNode : it->second;
}

std::string StyleTree::to_debug_tree() const {
    std::ostringstream os;
    std::vector<std::pair<StyleNodeId, size_t>> stack;
    if (root_) stack.emplace_back(root_, 0);
    while (!stack.empty()) {
        const auto [id, depth] = stack.back();
        stack.pop_back();
        const auto& n = nodes_[id];
        os << std::string(depth * 2, ' ');
        if (n.is_text) {
            std::string preview = n.text;
            if (preview.size() > 48) preview = preview.substr(0, 45) + "...";
            for (char& c : preview) {
                if (c == '\n' || c == '\t') c = ' ';
            }
            os << "#text \"" << preview << "\"";
            if (n.subtree_display_none) os << " [display:none subtree]";
        } else {
            os << "<" << doc_->tag_name(n.dom_node) << ">";
            if (n.subtree_display_none) os << " [display:none]";
            os << "\n" << std::string(depth * 2 + 2, ' ')
               << computed_style_to_debug_string(n.style);
        }
        os << "\n";
        for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) {
            stack.emplace_back(*it, depth + 1);
        }
    }
    return os.str();
}

namespace {

const RuleSet& ua_rule_set() {
    static const RuleSet rs = [] {
        const auto active = css::collect_active_rules(ua_stylesheet(), 0, 1024, 768);
        return RuleSet(active);
    }();
    return rs;
}

}  // namespace

ComputedStyle compute_element_style(const dom::Document& doc, dom::NodeId element,
                                    const ComputedStyle* parent_style,
                                    const ComputedStyle& root_style,
                                    const std::vector<css::MatchedRuleRef>& active_rules,
                                    const css::Stylesheet& ua_sheet, const StyleContext& ctx,
                                    std::vector<CascadeRecord>* log) {
    if (&ua_sheet == &ua_stylesheet()) {
        return compute_element_style(doc, element, parent_style, root_style, RuleSet(active_rules),
                                     ua_rule_set(), ctx, log);
    }
    const auto ua_active = css::collect_active_rules(ua_sheet, 0, 1024, 768);
    return compute_element_style(doc, element, parent_style, root_style, RuleSet(active_rules),
                                 RuleSet(ua_active), ctx, log);
}

ComputedStyle compute_element_style(const dom::Document& doc, dom::NodeId element,
                                    const ComputedStyle* parent_style,
                                    const ComputedStyle& root_style,
                                    const RuleSet& author_rules, const RuleSet& ua_rules,
                                    const StyleContext& ctx, std::vector<CascadeRecord>* log,
                                    const Bloom128* ancestors_hint) {
    using P = css::PropertyId;
    std::array<Candidate, kPropCount> winners;
    std::array<Candidate, kPropCount> ua_winners;
    std::unordered_map<std::string, Candidate> custom_winners;
    // Hoisted so Candidate::decl pointers into hints / inline declarations stay valid.
    std::vector<css::Declaration> hints;
    std::vector<css::Declaration> inline_decls;

    auto consider = [&](const css::Declaration& decl, int base_origin, bool inline_style,
                        css::Specificity spec, uint64_t order) {
        // CSS 2.2 §6.4.1: UA important (4) > author important (3) > author normal (2)
        // > presentational hints (1) > UA normal (0).
        const int origin = decl.important ? (base_origin == 0 ? 4 : 3) : base_origin;
        Candidate cand{origin, inline_style, spec, order, &decl};
        if (decl.id == P::kCustomProperty) {
            auto it = custom_winners.find(decl.custom_name);
            if (it == custom_winners.end() || cand.beats(it->second)) {
                custom_winners[decl.custom_name] = cand;
            }
            return;
        }
        const size_t idx = static_cast<size_t>(decl.id);
        if (idx == 0 || idx >= kPropCount) return;
        if (winners[idx].origin < 0 || cand.beats(winners[idx])) winners[idx] = cand;
        if (origin == 0 || origin == 4) {
            if (ua_winners[idx].origin < 0 || cand.beats(ua_winners[idx])) ua_winners[idx] = cand;
        }
    };

    auto* prof = profile::active();
    profile::ScopedTimer match_timer(&profile::PipelineProfile::selector_match_ms);
    auto match_bucketed = [&](const BucketedSelector& bs, int base_origin) {
        if (prof) ++prof->selectors_tested;
        if (!matches_selector(doc, element, *bs.selector, ctx.dynamic_state)) return;
        if (prof) ++prof->rules_matched;
        for (const auto& decl : bs.rule->declarations) {
            consider(decl, base_origin, false, bs.selector->specificity, bs.cascade_order);
        }
    };

    const Bloom128 local_ancestors =
        ancestors_hint ? Bloom128{} : compute_ancestor_bloom(doc, element);
    const Bloom128 ancestors = ancestors_hint ? *ancestors_hint : local_ancestors;

    // 1. UA stylesheet (selector-level bucketing: Candidate::beats keeps max specificity
    //    across multiple matching selectors of the same rule, independent of visit order).
    ua_rules.for_each_candidate(doc, element, ancestors, [&](const BucketedSelector& bs) {
        if (prof) ++prof->rules_tested;
        match_bucketed(bs, 0);
    });

    // 2. Presentational hints (author level 0: below all author style sheets)
    uint64_t next_local_order = 0;
    collect_presentational_hints(doc, element, hints);
    for (const auto& decl : hints) consider(decl, 1, false, {}, next_local_order++);

    // 3. Author style sheets (document order already encoded in cascade_order)
    author_rules.for_each_candidate(doc, element, ancestors, [&](const BucketedSelector& bs) {
        if (prof) ++prof->rules_tested;
        match_bucketed(bs, 2);
    });

    // 4. Inline style attribute (author level, specificity above all IDs)
    if (auto style_attr = doc.get_attribute(element, "style"); style_attr && !style_attr->empty()) {
        inline_decls = css::parse_inline_style(*style_attr);
        const uint64_t inline_base = (1ULL << 62);  // after all stylesheet rules
        for (size_t i = 0; i < inline_decls.size(); ++i) {
            consider(inline_decls[i], 2, true, {}, inline_base + i);
        }
    }
    match_timer.stop();

    ComputedStyle out;
    const double parent_font = parent_style ? parent_style->font_size : ctx.initial_font_size;
    const double rem_base = parent_style ? root_style.font_size : ctx.initial_font_size;

    // Pre-seed all 10 inherited longhands + CoW custom property map from the parent.
    // Undeclared inherited properties below are then complete without any CssValue
    // round-trip (inherited_cascaded + re-parse) or custom-map deep copy.
    if (parent_style) out.copy_inherited_from(*parent_style);

    // Resolve custom properties first (inherited by default). Only elements that declare
    // at least one `--*` winner materialize a private map; all others share the parent's.
    if (!custom_winners.empty()) {
        CustomMap custom = parent_style ? parent_style->custom_props() : CustomMap{};
        for (const auto& [name, cand] : custom_winners) {
            std::optional<css::CssValue> resolved;
            if (contains_var(cand.decl->value)) {
                CustomMap lookup = custom;
                lookup.erase(name);  // a property referencing itself is cyclic -> invalid
                resolved = substitute_vars(cand.decl->value, lookup, 0);
            } else {
                resolved = cand.decl->value;
            }
            if (resolved && css::is_css_keyword(*resolved, "initial")) {
                // CSS Custom Properties §3.3.1: `initial` is the guaranteed-invalid value.
                custom[name] = css::Keyword{"__guaranteed_invalid__"};
            } else if (resolved && css::is_css_keyword(*resolved, "inherit")) {
                if (!parent_style || !parent_style->custom_props().count(name)) custom.erase(name);
            } else if (resolved && css::is_css_keyword(*resolved, "unset")) {
                // Custom properties are inherited: unset == inherit (erase if absent).
                if (!parent_style || !parent_style->custom_props().count(name)) custom.erase(name);
            } else if (resolved && css::is_css_keyword(*resolved, "revert")) {
                custom.erase(name);
            } else if (resolved && !css::is_global_keyword(*resolved)) {
                custom[name] = std::move(*resolved);
            } else {
                // Cyclic / invalid at computed-value time -> guaranteed-invalid.
                custom[name] = css::Keyword{"__guaranteed_invalid__"};
            }
        }
        out.custom_properties = std::make_shared<const CustomMap>(std::move(custom));
    }

    static const std::array<css::CssValue, kPropCount> kInitialValues = [] {
        std::array<css::CssValue, kPropCount> init{};
        for (size_t i = 0; i < kPropCount; ++i) {
            init[i] = initial_value(static_cast<css::PropertyId>(i));
        }
        return init;
    }();

    // Compute effective cascaded value for each longhand after var() & global keywords.
    // Non-owning pointers avoid copying CssValues for the overwhelmingly common cases
    // (explicit non-global declaration or static initial value).
    std::array<const css::CssValue*, kPropCount> cascaded{};
    std::array<std::optional<css::CssValue>, kPropCount> owned{};
    static_assert(kPropCount <= 64, "declared-property bitmask assumes <= 64 longhands");
    uint64_t declared = 0;
    auto has = [&](css::PropertyId id) -> bool {
        return ((declared >> static_cast<unsigned>(id)) & 1ULL) != 0;
    };
    for (size_t i = 1; i < kPropCount; ++i) {
        const auto id = static_cast<css::PropertyId>(i);
        if (winners[i].origin < 0) {
            cascaded[i] = &kInitialValues[i];
            continue;
        }
        declared |= (1ULL << i);
        const css::CssValue* val = &winners[i].decl->value;
        if (contains_var(*val)) {
            auto sub = substitute_vars(*val, out.custom_props(), 0);
            if (sub && css::validate_value(id, *sub)) {
                owned[i] = std::move(*sub);
            } else {
                // Invalid at computed-value time behaves as `unset` (CSS Variables §3.2).
                owned[i] = css::Keyword{"unset"};
            }
            val = &*owned[i];
        }
        if (const auto* kw = css::get_if<css::Keyword>(val);
            kw && (kw->name == "inherit" || kw->name == "initial" || kw->name == "unset" ||
                   kw->name == "revert")) {
            std::optional<css::CssValue> parent_val;
            if (parent_style) parent_val = inherited_cascaded(id, *parent_style);
            std::optional<css::CssValue> ua_val;
            if (ua_winners[i].origin >= 0) ua_val = ua_winners[i].decl->value;
            owned[i] = resolve_global(id, *val, parent_val, ua_val);
            val = &*owned[i];
        }
        cascaded[i] = val;
        if (prof) ++prof->cascade_records;
        if (log) {
            log->push_back({id, winners[i].origin, winners[i].specificity, winners[i].inline_style,
                            winners[i].order, *val});
        }
    }

    auto cv = [&](css::PropertyId id) -> const css::CssValue& {
        return *cascaded[static_cast<size_t>(id)];
    };
    using css::Keyword;

    // --- Step A: font-size (em/% resolve against PARENT font-size) ---
    // Root must still evaluate `medium` against ctx.initial_font_size; non-root elements
    // without a font-size declaration already hold parent_style->font_size.
    if (!parent_style || has(P::kFontSize)) {
        const UnitContext uc{parent_font, rem_base, &ctx};
        const auto& v = cv(P::kFontSize);
        double size = parent_font;
        if (const auto* len = css::get_if<css::Length>(&v)) {
            size = length_to_px(*len, uc).value_or(parent_font);
        } else if (const auto* pct = css::get_if<css::Percentage>(&v)) {
            size = parent_font * pct->value / 100.0;
        } else if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
            if (fn->name == "calc") size = Size::calc(absolutize_calc_units(fn->raw_text, uc)).resolve(parent_font, parent_font);
        } else if (const auto* kw = css::get_if<Keyword>(&v)) {
            // CSS Fonts 3 §5 / CSS2.2 §15.7 absolute scale (medium = 16px base)
            if (kw->name == "xx-small") size = ctx.initial_font_size * (3.0 / 5.0);
            else if (kw->name == "x-small") size = ctx.initial_font_size * (3.0 / 4.0);
            else if (kw->name == "small") size = ctx.initial_font_size * (8.0 / 9.0);
            else if (kw->name == "medium") size = ctx.initial_font_size;
            else if (kw->name == "large") size = ctx.initial_font_size * (6.0 / 5.0);
            else if (kw->name == "x-large") size = ctx.initial_font_size * (3.0 / 2.0);
            else if (kw->name == "xx-large") size = ctx.initial_font_size * 2.0;
            else if (kw->name == "smaller") size = parent_font / 1.2;
            else if (kw->name == "larger") size = parent_font * 1.2;
        }
        out.font_size = std::max(0.0, size);
    }

    // --- Step B: color (inherited; resolves currentcolor for other properties) ---
    if (!parent_style || has(P::kColor)) {
        out.color = to_color(cv(P::kColor), parent_style ? parent_style->color : css::Color::black(),
                             parent_style ? parent_style->color : css::Color::black());
    }

    // CSS Values 3 §5.1.2: on the root element itself, rem in non-font-size
    // properties refers to the root's computed font-size.
    const UnitContext uc{out.font_size, parent_style ? root_style.font_size : out.font_size, &ctx};

    // --- Step C: display & box (undeclared properties keep ComputedStyle initial defaults) ---
    if (has(P::kDisplay)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kDisplay))) {
            out.display = to_display(kw->name);
        }
    }
    if (has(P::kBoxSizing) && css::is_css_keyword(cv(P::kBoxSizing), "border-box")) {
        out.box_sizing = BoxSizing::kBorderBox;
    }

    if (has(P::kWidth)) out.width = to_size(cv(P::kWidth), true, false, uc);
    if (has(P::kHeight)) out.height = to_size(cv(P::kHeight), true, false, uc);
    if (has(P::kMinWidth)) out.min_width = to_size(cv(P::kMinWidth), false, false, uc);
    if (has(P::kMaxWidth)) out.max_width = to_size(cv(P::kMaxWidth), false, true, uc);
    if (has(P::kMinHeight)) out.min_height = to_size(cv(P::kMinHeight), false, false, uc);
    if (has(P::kMaxHeight)) out.max_height = to_size(cv(P::kMaxHeight), false, true, uc);

    if (has(P::kMarginTop)) out.margin.top = to_size(cv(P::kMarginTop), true, false, uc);
    if (has(P::kMarginRight)) out.margin.right = to_size(cv(P::kMarginRight), true, false, uc);
    if (has(P::kMarginBottom)) out.margin.bottom = to_size(cv(P::kMarginBottom), true, false, uc);
    if (has(P::kMarginLeft)) out.margin.left = to_size(cv(P::kMarginLeft), true, false, uc);
    if (has(P::kPaddingTop)) out.padding.top = to_size(cv(P::kPaddingTop), false, false, uc);
    if (has(P::kPaddingRight)) out.padding.right = to_size(cv(P::kPaddingRight), false, false, uc);
    if (has(P::kPaddingBottom)) out.padding.bottom = to_size(cv(P::kPaddingBottom), false, false, uc);
    if (has(P::kPaddingLeft)) out.padding.left = to_size(cv(P::kPaddingLeft), false, false, uc);

    auto border_width_px = [&](const css::CssValue& v) -> double {
        if (const auto* kw = css::get_if<Keyword>(&v)) {
            if (kw->name == "thin") return 1.0;
            if (kw->name == "medium") return 3.0;
            if (kw->name == "thick") return 5.0;
        }
        if (const auto* len = css::get_if<css::Length>(&v)) {
            return std::max(0.0, length_to_px(*len, uc).value_or(0.0));
        }
        if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
            if (fn->name == "calc") return Size::calc(absolutize_calc_units(fn->raw_text, uc)).resolve(0.0, 0.0);
        }
        return 0.0;
    };
    auto edge_style = [&](P id) {
        if (!has(id)) return BorderStyle::kNone;
        if (const auto* kw = css::get_if<Keyword>(&cv(id))) {
            return to_border_style(kw->name).value_or(BorderStyle::kNone);
        }
        return BorderStyle::kNone;
    };
    out.border_style = {edge_style(P::kBorderTopStyle), edge_style(P::kBorderRightStyle),
                        edge_style(P::kBorderBottomStyle), edge_style(P::kBorderLeftStyle)};
    // CSS2.2 §8.5.1 / CSSOM resolved value: used border width is 0 when style is none/hidden;
    // active style without declared width falls back to initial `medium` (3px) via cv().
    auto side_bw = [&](P width_id, BorderStyle st) -> double {
        if (st == BorderStyle::kNone || st == BorderStyle::kHidden) return 0.0;
        return border_width_px(cv(width_id));
    };
    out.border_width = {side_bw(P::kBorderTopWidth, out.border_style.top),
                        side_bw(P::kBorderRightWidth, out.border_style.right),
                        side_bw(P::kBorderBottomWidth, out.border_style.bottom),
                        side_bw(P::kBorderLeftWidth, out.border_style.left)};
    auto side_bc = [&](P id) -> css::Color {
        // Initial border-color is currentcolor == out.color.
        return has(id) ? to_color(cv(id), out.color, out.color) : out.color;
    };
    out.border_color = {side_bc(P::kBorderTopColor), side_bc(P::kBorderRightColor),
                        side_bc(P::kBorderBottomColor), side_bc(P::kBorderLeftColor)};

    if (has(P::kBackgroundColor)) {
        out.background_color = to_color(cv(P::kBackgroundColor), out.color, css::Color::transparent());
    }

    // --- Step D: typography ---
    if (has(P::kFontFamily)) {
        if (const auto* lv = css::get_if<css::ListValue>(&cv(P::kFontFamily))) {
            FontFamilyList::Vec fams;
            fams.reserve(lv->items.size());
            for (const auto& item : lv->items) {
                if (const auto* s = css::get_if<css::StringValue>(&item)) fams.push_back(s->value);
                else if (const auto* k = css::get_if<Keyword>(&item)) fams.push_back(k->name);
            }
            out.font_families = fams.empty() ? FontFamilyList{} : FontFamilyList(std::move(fams));
        } else if (const auto* s = css::get_if<css::StringValue>(&cv(P::kFontFamily))) {
            out.font_families = {s->value};
        }
    }

    if (has(P::kFontWeight)) {
        const int parent_weight = parent_style ? parent_style->font_weight : 400;
        const auto& v = cv(P::kFontWeight);
        if (const auto* num = css::get_if<css::Number>(&v)) {
            out.font_weight = std::clamp(static_cast<int>(std::lround(num->value)), 1, 1000);
        } else if (const auto* kw = css::get_if<Keyword>(&v)) {
            if (kw->name == "normal") out.font_weight = 400;
            else if (kw->name == "bold") out.font_weight = 700;
            else if (kw->name == "bolder") {
                // CSS Fonts 4 §6.3 relative weight table
                out.font_weight = parent_weight < 350 ? 400
                                  : parent_weight < 550 ? 700
                                  : parent_weight < 750 ? 900 : 900;
            } else if (kw->name == "lighter") {
                out.font_weight = parent_weight < 550 ? 100
                                  : parent_weight < 750 ? 400 : 700;
            }
        }
    }

    if (has(P::kFontStyle)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kFontStyle))) {
            if (kw->name == "italic") out.font_style = FontStyle::kItalic;
            else if (kw->name == "oblique") out.font_style = FontStyle::kOblique;
            else out.font_style = FontStyle::kNormal;
        }
    }

    if (has(P::kLineHeight)) {
        const auto& v = cv(P::kLineHeight);
        if (const auto* num = css::get_if<css::Number>(&v)) {
            out.line_height = {LineHeight::Kind::kMultiplier, std::max(0.0, num->value)};
        } else if (const auto* len = css::get_if<css::Length>(&v)) {
            out.line_height = {LineHeight::Kind::kPx, std::max(0.0, length_to_px(*len, uc).value_or(out.font_size * 1.2))};
        } else if (const auto* pct = css::get_if<css::Percentage>(&v)) {
            // CSS2.2 §10.8.1: percentage line-height computes to absolute px against
            // the element's OWN font-size before inheritance.
            out.line_height = {LineHeight::Kind::kPx, std::max(0.0, out.font_size * pct->value / 100.0)};
        } else if (const auto* fn = css::get_if<css::FunctionValue>(&v)) {
            if (fn->name == "calc") {
                out.line_height = {LineHeight::Kind::kPx,
                                   std::max(0.0, Size::calc(absolutize_calc_units(fn->raw_text, uc))
                                                     .resolve(out.font_size, out.font_size * 1.2))};
            }
        } else {
            out.line_height = {LineHeight::Kind::kNormal, 0.0};
        }
    }

    if (has(P::kTextAlign)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kTextAlign))) {
            if (kw->name == "right" || kw->name == "end") out.text_align = TextAlign::kRight;
            else if (kw->name == "center") out.text_align = TextAlign::kCenter;
            else if (kw->name == "justify") out.text_align = TextAlign::kJustify;
            else out.text_align = TextAlign::kLeft;
        }
    }

    if (has(P::kTextDecorationLine)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kTextDecorationLine))) {
            if (kw->name == "underline") out.text_decoration = kDecoUnderline;
            else if (kw->name == "overline") out.text_decoration = kDecoOverline;
            else if (kw->name == "line-through") out.text_decoration = kDecoLineThrough;
            else out.text_decoration = kDecoNone;
        } else if (const auto* lv = css::get_if<css::ListValue>(&cv(P::kTextDecorationLine))) {
            uint8_t mask = 0;
            for (const auto& item : lv->items) {
                if (css::is_css_keyword(item, "underline")) mask |= kDecoUnderline;
                if (css::is_css_keyword(item, "overline")) mask |= kDecoOverline;
                if (css::is_css_keyword(item, "line-through")) mask |= kDecoLineThrough;
            }
            out.text_decoration = mask;
        }
    }

    if (has(P::kWhiteSpace)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kWhiteSpace))) {
            if (kw->name == "pre") out.white_space = WhiteSpace::kPre;
            else if (kw->name == "nowrap") out.white_space = WhiteSpace::kNowrap;
            else if (kw->name == "pre-wrap") out.white_space = WhiteSpace::kPreWrap;
            else if (kw->name == "pre-line") out.white_space = WhiteSpace::kPreLine;
            else out.white_space = WhiteSpace::kNormal;
        }
    }

    if (has(P::kVerticalAlign)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kVerticalAlign))) {
            out.vertical_align_keyword = kw->name;
            out.vertical_align = Size::auto_();
        } else {
            out.vertical_align = to_size(cv(P::kVerticalAlign), false, false, uc);
            out.vertical_align_keyword.clear();
        }
    }

    if (has(P::kVisibility)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kVisibility))) {
            out.visibility = kw->name == "visible" ? Visibility::kVisible : Visibility::kHidden;
        }
    }

    if (has(P::kOpacity)) {
        if (const auto* num = css::get_if<css::Number>(&cv(P::kOpacity))) {
            out.opacity = std::clamp(num->value, 0.0, 1.0);
        } else if (const auto* pct = css::get_if<css::Percentage>(&cv(P::kOpacity))) {
            out.opacity = std::clamp(pct->value / 100.0, 0.0, 1.0);
        }
    }

    if (has(P::kListStyleType)) {
        if (const auto* kw = css::get_if<Keyword>(&cv(P::kListStyleType))) {
            const std::string& n = kw->name;
            if (n == "circle") out.list_style_type = ListStyleType::kCircle;
            else if (n == "square") out.list_style_type = ListStyleType::kSquare;
            else if (n == "decimal") out.list_style_type = ListStyleType::kDecimal;
            else if (n == "decimal-leading-zero") out.list_style_type = ListStyleType::kDecimalLeadingZero;
            else if (n == "lower-roman") out.list_style_type = ListStyleType::kLowerRoman;
            else if (n == "upper-roman") out.list_style_type = ListStyleType::kUpperRoman;
            else if (n == "lower-alpha") out.list_style_type = ListStyleType::kLowerAlpha;
            else if (n == "upper-alpha") out.list_style_type = ListStyleType::kUpperAlpha;
            else if (n == "none") out.list_style_type = ListStyleType::kNone;
            else out.list_style_type = ListStyleType::kDisc;
        }
    }

    return out;
}

namespace {

bool link_rel_is_stylesheet(std::string_view rel) {
    bool has_sheet = false;
    for (std::string_view tok : util::split_ascii_whitespace(rel)) {
        if (util::ascii_iequals(tok, "alternate")) return false;
        if (util::ascii_iequals(tok, "stylesheet")) has_sheet = true;
    }
    return has_sheet;
}

void apply_media_attribute(const dom::Document& doc, dom::NodeId id, css::Stylesheet& sheet) {
    const auto media = doc.get_attribute(id, "media");
    if (!media) return;
    const auto m = util::trim_ascii_whitespace(*media);
    if (m.empty() || util::ascii_iequals(m, "all")) return;
    css::MediaRule mr;
    if (auto q = css::parse_media_query(m)) {
        mr.query = std::move(*q);
    } else {
        mr.query.media_type = "__invalid__";  // unknown media query behaves as `not all`
    }
    mr.rules = std::move(sheet.rules);
    sheet.rules.clear();
    sheet.rules.emplace_back(std::move(mr));
}

}  // namespace

namespace {

bool compound_reads_style_attr(const css::CompoundSelector& c) {
    for (const auto& part : c.parts) {
        if (const auto* at = std::get_if<css::AttributeSelector>(&part)) {
            if (util::ascii_iequals(at->name, "style")) return true;
        } else if (const auto* ps = std::get_if<css::PseudoClassSelector>(&part)) {
            for (const auto& sub : ps->sub_selectors) {
                for (const auto& sc : sub.compounds) {
                    if (compound_reads_style_attr(sc)) return true;
                }
            }
        }
    }
    return false;
}

bool selector_reads_style_attr(const css::ComplexSelector& sel) {
    for (const auto& c : sel.compounds) {
        if (compound_reads_style_attr(c)) return true;
    }
    return false;
}

bool same_layout_inputs(const StyleNode& sn, const ComputedStyle& next) {
    return sn.is_text ? same_text_layout_inputs(sn.style, next)
                      : same_element_layout_inputs(sn.style, next);
}

}  // namespace

std::unique_ptr<AuthorStyles> assemble_author_styles(
    const dom::Document& doc, const std::vector<ExternalSheet>& external_sheets,
    const StyleContext& ctx,
    const std::unordered_map<uint32_t, css::Stylesheet>* inline_style_sheets) {
    profile::ScopedTimer rules_timer(&profile::PipelineProfile::style_rules_ms);
    auto out = std::make_unique<AuthorStyles>();
    out->viewport_width = ctx.viewport_width;
    out->viewport_height = ctx.viewport_height;

    std::unordered_map<uint32_t, const css::Stylesheet*> external_by_link;
    for (const auto& ext : external_sheets) {
        if (ext.link_element) external_by_link[ext.link_element.index] = &ext.sheet;
    }

    auto& owned_sheets = out->owned_sheets;
    std::vector<const css::Stylesheet*> ordered_sheets;
    for (dom::NodeId id : doc.descendants(doc.root(), true)) {
        if (!doc.as_element(id)) continue;
        const std::string_view tag = doc.tag_name(id);
        if (tag == "style") {
            if (doc.has_attribute(id, "disabled")) continue;
            const css::Stylesheet* preloaded = nullptr;
            if (inline_style_sheets) {
                if (auto pre = inline_style_sheets->find(id.index); pre != inline_style_sheets->end()) {
                    preloaded = &pre->second;
                }
            }
            if (preloaded) {
                owned_sheets.emplace_back(id, *preloaded);
            } else {
                owned_sheets.emplace_back(id, css::parse_css(doc.text_content(id), "<style>"));
            }
            apply_media_attribute(doc, id, owned_sheets.back().second);
            ordered_sheets.push_back(&owned_sheets.back().second);
        } else if (tag == "link") {
            const auto rel = doc.get_attribute(id, "rel");
            if (!rel || !link_rel_is_stylesheet(*rel) || doc.has_attribute(id, "disabled")) continue;
            auto it = external_by_link.find(id.index);
            if (it == external_by_link.end()) continue;
            const auto media = doc.get_attribute(id, "media");
            const bool has_media =
                media && !util::trim_ascii_whitespace(*media).empty() &&
                !util::ascii_iequals(util::trim_ascii_whitespace(*media), "all");
            if (has_media) {
                owned_sheets.emplace_back(id, *it->second);
                apply_media_attribute(doc, id, owned_sheets.back().second);
                ordered_sheets.push_back(&owned_sheets.back().second);
            } else {
                ordered_sheets.push_back(it->second);
            }
        }
    }

    for (size_t i = 0; i < ordered_sheets.size(); ++i) {
        auto part = css::collect_active_rules(*ordered_sheets[i], i + 1, ctx.viewport_width,
                                              ctx.viewport_height);
        out->active_rules.insert(out->active_rules.end(), part.begin(), part.end());
    }
    if (auto* p = profile::active()) p->css_rules += out->active_rules.size();
    out->rules.build(out->active_rules);
    for (const auto& ref : out->active_rules) {
        for (const auto& sel : ref.rule->selectors) {
            if (selector_reads_style_attr(sel)) {
                out->selects_style_attr = true;
                break;
            }
        }
        if (out->selects_style_attr) break;
    }
    return out;
}

StyleTree build_style_tree(
    const dom::Document& doc, const std::vector<ExternalSheet>& external_sheets,
    const StyleContext& ctx,
    const std::unordered_map<uint32_t, css::Stylesheet>* inline_style_sheets) {
    auto author = assemble_author_styles(doc, external_sheets, ctx, inline_style_sheets);
    return build_style_tree_with_rules(doc, *author, ctx);
}

StyleTree build_style_tree_with_rules(const dom::Document& doc, const AuthorStyles& author,
                                      const StyleContext& ctx) {
    StyleTree tree(doc);
    const RuleSet& author_rules = author.rules;
    const RuleSet& ua_rules = ua_rule_set();
    profile::ScopedTimer compute_timer(&profile::PipelineProfile::style_compute_ms);

    // Find the document element (<html>).
    dom::NodeId doc_el = doc.first_child(doc.root());
    while (doc_el && !doc.as_element(doc_el)) doc_el = doc.next_sibling(doc_el);
    if (!doc_el) return tree;

    // Every StyleNode consumes one distinct DOM node; +1 sentinel means nodes_ can
    // never reallocate during the DFS, so references into tree[id].style stay valid.
    tree.reserve(doc.allocated_node_count());
    const StyleNodeId root_id = static_cast<StyleNodeId>(tree.nodes().size());
    StyleNode root_node;
    root_node.dom_node = doc_el;
    root_node.style = compute_element_style(
        doc, doc_el, nullptr, ComputedStyle{}, author_rules, ua_rules, ctx,
        ctx.record_cascade ? &tree.cascade_log[root_id] : nullptr);
    root_node.subtree_display_none = root_node.style.display == Display::kNone;
    tree.add_node(std::move(root_node));
    tree.set_root(root_id);
    const ComputedStyle& root_style = tree[root_id].style;

    // Iterative DFS building the Style Tree (stack-safe for deep DOMs).
    // Frames carry StyleNodeId indirection instead of copying ComputedStyle per child.
    struct Frame {
        dom::NodeId dom_id;
        StyleNodeId style_parent;
        StyleNodeId inherit_from;
        Bloom128 ancestors;
        bool hidden;
    };

    const Bloom128 root_bloom = element_self_bloom(doc, doc_el);
    std::vector<Frame> stack;
    for (dom::NodeId c = doc.last_child(doc_el); c; c = doc.prev_sibling(c)) {
        stack.push_back({c, root_id, root_id, root_bloom, root_style.display == Display::kNone});
    }

    while (!stack.empty()) {
        const Frame frame = stack.back();
        stack.pop_back();

        if (const auto* txt = doc.as_text(frame.dom_id)) {
            if (frame.hidden) continue;
            StyleNode tn;
            tn.parent = frame.style_parent;
            tn.dom_node = frame.dom_id;
            tn.is_text = true;
            tn.text = txt->data;
            tn.style = tree[frame.inherit_from].style;  // text inherits font/color/line-height
            tn.style.display = Display::kInline;
            const StyleNodeId tid = tree.add_node(std::move(tn));
            tree[frame.style_parent].children.push_back(tid);
            continue;
        }
        if (!doc.as_element(frame.dom_id)) continue;  // skip comments

        const StyleNodeId next_id = static_cast<StyleNodeId>(tree.nodes().size());
        StyleNode sn;
        sn.parent = frame.style_parent;
        sn.dom_node = frame.dom_id;
        if (frame.hidden) {
            // Inside display:none subtree: no boxes generated (CSS2.2 §9.2.4).
            sn.style = tree[frame.inherit_from].style;
            sn.style.display = Display::kNone;
            sn.subtree_display_none = true;
        } else {
            sn.style = compute_element_style(doc, frame.dom_id, &tree[frame.inherit_from].style,
                                             root_style, author_rules, ua_rules, ctx,
                                             ctx.record_cascade ? &tree.cascade_log[next_id]
                                                                : nullptr,
                                             &frame.ancestors);
            sn.subtree_display_none = sn.style.display == Display::kNone;
        }
        const bool hidden = sn.subtree_display_none;
        const Bloom128 child_ancestors =
            frame.hidden ? frame.ancestors : (frame.ancestors | element_self_bloom(doc, frame.dom_id));
        const StyleNodeId sid = tree.add_node(std::move(sn));
        tree[frame.style_parent].children.push_back(sid);

        for (dom::NodeId c = doc.last_child(frame.dom_id); c; c = doc.prev_sibling(c)) {
            stack.push_back({c, sid, sid, child_ancestors, hidden});
        }
    }

    return tree;
}

bool restyle_subtree_in_place(StyleTree& tree, dom::NodeId subtree_root,
                              const AuthorStyles& author, const StyleContext& ctx,
                              bool* geometry_changed) {
    if (geometry_changed) *geometry_changed = false;
    if (author.selects_style_attr || !tree.root() || !subtree_root) return false;
    const dom::Document& doc = tree.document();
    if (!doc.is_valid(subtree_root) || !doc.as_element(subtree_root)) return false;
    const StyleNodeId start = tree.style_node_for(subtree_root);
    if (!start) return false;

    // Pre-pass: if the subtree root's display:none state would flip, node pruning changes
    // -> caller must do a full rebuild before we mutate anything structural.
    profile::ScopedTimer compute_timer(&profile::PipelineProfile::style_compute_ms);
    const RuleSet& ua_rules = ua_rule_set();
    const bool is_root = start == tree.root();
    const StyleNodeId parent_sid = tree[start].parent;
    const ComputedStyle* parent_style =
        (!is_root && parent_sid) ? &tree[parent_sid].style : nullptr;
    const ComputedStyle& root_style = tree[tree.root()].style;
    const Bloom128 base_ancestors = compute_ancestor_bloom(doc, subtree_root);

    if (ctx.record_cascade) tree.cascade_log[start].clear();
    ComputedStyle start_next;
    // Only an ancestor's display:none lets us skip recomputing `start` itself. When `start`
    // had its OWN display:none, it MUST be recomputed so `display: none -> block` flips back.
    if (parent_style && tree[parent_sid].subtree_display_none) {
        start_next = *parent_style;
        start_next.display = Display::kNone;
    } else {
        start_next = compute_element_style(doc, subtree_root, parent_style, root_style,
                                           author.rules, ua_rules, ctx,
                                           ctx.record_cascade ? &tree.cascade_log[start] : nullptr,
                                           &base_ancestors);
    }
    const bool start_hidden = (parent_style && tree[parent_sid].subtree_display_none) ||
                              start_next.display == Display::kNone;
    if (start_hidden != tree[start].subtree_display_none) return false;

    struct Item {
        StyleNodeId sid;
        Bloom128 ancestors;
        bool parent_hidden;
    };
    bool geom_changed = !same_layout_inputs(tree[start], start_next);
    Bloom128 start_self = element_self_bloom(doc, subtree_root);
    if (geom_changed && is_root) {
        // Root font-size / rem base changed: captured root_style reference is about to be
        // updated in place below, which is exactly what descendants must read.
    }
    tree[start].style = std::move(start_next);

    std::vector<Item> stack;
    for (auto it = tree[start].children.rbegin(); it != tree[start].children.rend(); ++it) {
        stack.push_back({*it, base_ancestors | start_self, start_hidden});
    }
    while (!stack.empty()) {
        const Item item = stack.back();
        stack.pop_back();
        const StyleNode& cur_snap = tree[item.sid];
        const StyleNodeId psid = cur_snap.parent;
        const ComputedStyle& pstyle = tree[psid].style;

        if (cur_snap.is_text) {
            if (item.parent_hidden) return false;  // structural mismatch -> full rebuild
            ComputedStyle next = pstyle;
            next.display = Display::kInline;
            if (!same_layout_inputs(cur_snap, next)) geom_changed = true;
            tree[item.sid].style = std::move(next);
            continue;
        }
        const dom::NodeId el = cur_snap.dom_node;
        if (!doc.is_valid(el) || !doc.as_element(el)) return false;
        ComputedStyle next;
        if (item.parent_hidden) {
            next = pstyle;
            next.display = Display::kNone;
        } else {
            if (ctx.record_cascade) tree.cascade_log[item.sid].clear();
            next = compute_element_style(doc, el, &pstyle, tree[tree.root()].style, author.rules,
                                         ua_rules, ctx,
                                         ctx.record_cascade ? &tree.cascade_log[item.sid] : nullptr,
                                         &item.ancestors);
        }
        const bool hidden = item.parent_hidden || next.display == Display::kNone;
        if (hidden != cur_snap.subtree_display_none) return false;
        if (!same_layout_inputs(cur_snap, next)) geom_changed = true;
        const Bloom128 self =
            item.parent_hidden ? Bloom128{} : element_self_bloom(doc, el);
        tree[item.sid].style = std::move(next);
        const Bloom128 child_anc = item.parent_hidden ? item.ancestors : (item.ancestors | self);
        for (auto it = tree[item.sid].children.rbegin(); it != tree[item.sid].children.rend(); ++it) {
            stack.push_back({*it, child_anc, hidden});
        }
    }
    if (geometry_changed) *geometry_changed = geom_changed;
    return true;
}

}  // namespace toy::style

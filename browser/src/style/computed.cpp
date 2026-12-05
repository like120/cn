#include "toy/style/computed.hpp"

#include <cstdio>
#include <sstream>

#include "toy/css/tokenizer.hpp"
#include "toy/util/string.hpp"

namespace toy::style {

namespace {

// Recursive-descent evaluator for mixed-unit calc() at used-value time.
// Values are represented as the exact linear pair {px, pct_of_base}: adding
// px + % stays symbolic, '*'/'/' require one scalar side, avoiding premature
// percentage resolution when nested inside other operations.
struct AffineSize {
    double px = 0.0;
    double pct = 0.0;  // coefficient of percent_base
    bool number = false;
};

double eval_calc_expr(std::string_view expr, double percent_base) {
    struct Eval {
        css::CssTokenizer tok;
        css::CssToken cur;
        bool ok = true;

        explicit Eval(std::string_view s) : tok(s) { advance(); }
        void skip_ws() {
            while (cur.kind == css::CssTokenKind::kWhitespace) advance();
        }
        void advance() {
            do {
                cur = tok.next();
            } while (cur.kind == css::CssTokenKind::kWhitespace);
        }

        AffineSize primary() {
            if (cur.kind == css::CssTokenKind::kLeftParen) {
                advance();
                AffineSize v = sum();
                if (cur.kind != css::CssTokenKind::kRightParen) ok = false;
                else advance();
                return v;
            }
            if (cur.kind == css::CssTokenKind::kNumber) {
                const double n = cur.number;
                advance();
                return {n, 0.0, true};
            }
            if (cur.kind == css::CssTokenKind::kDimension) {
                if (util::to_ascii_lower(cur.value) != "px") { ok = false; return {}; }
                const double n = cur.number;
                advance();
                return {n, 0.0, false};
            }
            if (cur.kind == css::CssTokenKind::kPercentage) {
                const double n = cur.number / 100.0;
                advance();
                return {0.0, n, false};
            }
            ok = false;
            return {};
        }

        AffineSize product() {
            AffineSize a = primary();
            while (ok && cur.kind == css::CssTokenKind::kDelim && cur.value.size() == 1 &&
                   (cur.value[0] == '*' || cur.value[0] == '/')) {
                const char op = cur.value[0];
                advance();
                const AffineSize b = primary();
                if (op == '/') {
                    if (!b.number || b.px == 0.0) { ok = false; return {}; }
                    a.px /= b.px;
                    a.pct /= b.px;
                } else if (b.number) {
                    a.px *= b.px;
                    a.pct *= b.px;
                } else if (a.number) {
                    a = {a.px * b.px, a.px * b.pct, false};
                } else {
                    ok = false;
                    return {};
                }
            }
            return a;
        }

        AffineSize sum() {
            AffineSize a = product();
            while (ok && cur.kind == css::CssTokenKind::kDelim && cur.value.size() == 1 &&
                   (cur.value[0] == '+' || cur.value[0] == '-')) {
                const char op = cur.value[0];
                advance();
                const AffineSize b = product();
                if (op == '+') { a.px += b.px; a.pct += b.pct; }
                else { a.px -= b.px; a.pct -= b.pct; }
            }
            return a;
        }
    } ev{expr};

    const AffineSize result = ev.sum();
    if (!ev.ok || ev.cur.kind != css::CssTokenKind::kEof) return 0.0;
    return result.px + result.pct * percent_base;
}

}  // namespace

double Size::resolve(double percent_base, double fallback) const {
    switch (kind) {
        case Kind::kPx: return value;
        case Kind::kPercent: return percent_base * (value / 100.0);
        case Kind::kCalc: return eval_calc_expr(calc_expr, percent_base);
        case Kind::kAuto:
        case Kind::kNone: return fallback;
    }
    return fallback;
}

css::CssValue initial_value(css::PropertyId id) {
    using P = css::PropertyId;
    using css::Color;
    using css::Keyword;
    using css::Length;
    using css::LengthUnit;
    switch (id) {
        case P::kColor: return Color::black();  // CSS2.2 initial: depends on UA; black per UA
        case P::kBackgroundColor: return Color::transparent();
        case P::kDisplay: return Keyword{"inline"};
        case P::kWidth:
        case P::kHeight: return Keyword{"auto"};
        case P::kMinWidth:
        case P::kMinHeight: return Length{0.0, LengthUnit::kPx};
        case P::kMaxWidth:
        case P::kMaxHeight: return Keyword{"none"};
        case P::kMarginTop:
        case P::kMarginRight:
        case P::kMarginBottom:
        case P::kMarginLeft:
        case P::kPaddingTop:
        case P::kPaddingRight:
        case P::kPaddingBottom:
        case P::kPaddingLeft: return Length{0.0, LengthUnit::kPx};
        case P::kBorderTopWidth:
        case P::kBorderRightWidth:
        case P::kBorderBottomWidth:
        case P::kBorderLeftWidth: return Keyword{"medium"};
        case P::kBorderTopStyle:
        case P::kBorderRightStyle:
        case P::kBorderBottomStyle:
        case P::kBorderLeftStyle: return Keyword{"none"};
        case P::kBorderTopColor:
        case P::kBorderRightColor:
        case P::kBorderBottomColor:
        case P::kBorderLeftColor: return Keyword{"currentcolor"};
        case P::kFontSize: return Keyword{"medium"};
        case P::kFontFamily:
            return css::ListValue{{css::StringValue{"DejaVu Sans"}, css::StringValue{"sans-serif"}}, true};
        case P::kFontWeight: return Keyword{"normal"};
        case P::kFontStyle: return Keyword{"normal"};
        case P::kLineHeight: return Keyword{"normal"};
        case P::kTextAlign: return Keyword{"left"};
        case P::kTextDecorationLine: return Keyword{"none"};
        case P::kBoxSizing: return Keyword{"content-box"};
        case P::kWhiteSpace: return Keyword{"normal"};
        case P::kVerticalAlign: return Keyword{"baseline"};
        case P::kVisibility: return Keyword{"visible"};
        case P::kOpacity: return css::Number{1.0};
        case P::kListStyleType: return Keyword{"disc"};
        case P::kInvalid:
        case P::kCustomProperty:
        case P::kCount: return Keyword{"initial"};
    }
    return Keyword{"initial"};
}

std::string computed_style_to_debug_string(const ComputedStyle& s) {
    std::ostringstream os;
    auto size_str = [](const Size& z) -> std::string {
        std::ostringstream o;
        switch (z.kind) {
            case Size::Kind::kAuto: return "auto";
            case Size::Kind::kNone: return "none";
            case Size::Kind::kPx: o << z.value << "px"; break;
            case Size::Kind::kPercent: o << z.value << "%"; break;
            case Size::Kind::kCalc: return "calc(" + z.calc_expr + ")";
        }
        return o.str();
    };
    static constexpr const char* kDisplay[] = {"block", "inline", "inline-block", "list-item", "none"};
    os << "display=" << kDisplay[static_cast<int>(s.display)]
       << " color=" << css::color_to_string(s.color)
       << " background-color=" << css::color_to_string(s.background_color)
       << " font-size=" << s.font_size << "px"
       << " font-weight=" << s.font_weight
       << " line-height=" << (s.line_height.kind == LineHeight::Kind::kNormal
                                  ? "normal"
                                  : std::to_string(s.line_height.value) +
                                        (s.line_height.kind == LineHeight::Kind::kPx ? "px" : "*"))
       << "\n  width=" << size_str(s.width) << " height=" << size_str(s.height)
       << " margin=[" << size_str(s.margin.top) << " " << size_str(s.margin.right) << " "
       << size_str(s.margin.bottom) << " " << size_str(s.margin.left) << "]"
       << " padding=[" << size_str(s.padding.top) << " " << size_str(s.padding.right) << " "
       << size_str(s.padding.bottom) << " " << size_str(s.padding.left) << "]"
       << " border-width=[" << s.border_width.top << " " << s.border_width.right << " "
       << s.border_width.bottom << " " << s.border_width.left << "]";
    return os.str();
}

}  // namespace toy::style

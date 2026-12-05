#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "test_framework.hpp"
#include "toy/css/parser.hpp"
#include "toy/css/tokenizer.hpp"
#include "toy/util/number.hpp"

using namespace toy::css;

namespace {

const Declaration* find_decl(const std::vector<Declaration>& decls, PropertyId id) {
    for (const auto& d : decls) {
        if (d.id == id) return &d;
    }
    return nullptr;
}



}  // namespace

TEST_CASE("css: tokenizer numbers, escapes, comments, url forms, bad string") {
    CssTokenizer tz("/* c */ +1.5e2px -.5 20% 'a\\31 b' \"line\\\ncont\" url(img.png) url(\"q.png\") <!-- --> 'bad\nnext");
    (void)tz.next();  // whitespace following the comment
    auto t1 = tz.next();
    CHECK(t1.kind == CssTokenKind::kDimension);
    CHECK_NEAR(t1.number, 150.0, 1e-9);
    CHECK_EQ(t1.value, "px");
    (void)tz.next();  // ws
    auto t2 = tz.next();
    CHECK(t2.kind == CssTokenKind::kNumber);
    CHECK_NEAR(t2.number, -0.5, 1e-9);
    (void)tz.next();
    auto t3 = tz.next();
    CHECK(t3.kind == CssTokenKind::kPercentage);
    CHECK_NEAR(t3.number, 20.0, 1e-9);
    (void)tz.next();
    auto t4 = tz.next();
    CHECK(t4.kind == CssTokenKind::kString);
    CHECK_EQ(t4.value, "a1b");
    (void)tz.next();
    auto t5 = tz.next();
    CHECK(t5.kind == CssTokenKind::kString);
    CHECK_EQ(t5.value, "linecont");
    (void)tz.next();
    auto u1 = tz.next();
    CHECK(u1.kind == CssTokenKind::kUrl);
    CHECK_EQ(u1.value, "img.png");
    (void)tz.next();
    auto u2 = tz.next();
    CHECK(u2.kind == CssTokenKind::kFunction);  // quoted url -> function + string + ')'
    CHECK_EQ(u2.value, "url");
    auto u2s = tz.next();
    CHECK(u2s.kind == CssTokenKind::kString);
    CHECK_EQ(u2s.value, "q.png");
    CHECK(tz.next().kind == CssTokenKind::kRightParen);
    (void)tz.next();
    CHECK(tz.next().kind == CssTokenKind::kCdo);
    (void)tz.next();
    CHECK(tz.next().kind == CssTokenKind::kCdc);
    (void)tz.next();
    CHECK(tz.next().kind == CssTokenKind::kBadString);

    CssTokenizer unclosed_comment("a/* never closed");
    CHECK(unclosed_comment.next().kind == CssTokenKind::kIdent);
    CHECK(unclosed_comment.next().kind == CssTokenKind::kEof);
}

TEST_CASE("css: colors hex, rgb/rgba, hsl, named colors, case insensitivity") {
    CHECK_EQ(parse_hex_color("#f00").value(), (Color{255, 0, 0, 255}));
    CHECK_EQ(parse_hex_color("#ff000080").value(), (Color{255, 0, 0, 128}));
    CHECK_EQ(parse_hex_color("#0f08").value(), (Color{0, 255, 0, 136}));
    CHECK(!parse_hex_color("#12345").has_value());
    CHECK_EQ(parse_named_color("rebeccapurple").value(), (Color{102, 51, 153, 255}));
    CHECK_EQ(parse_named_color("ReD").value(), (Color{255, 0, 0, 255}));
    CHECK_EQ(parse_named_color("transparent").value(), (Color{0, 0, 0, 0}));
    CHECK_EQ(hsl_to_rgb(120.0, 1.0, 0.5), (Color{0, 255, 0, 255}));
    CHECK_EQ(hsl_to_rgb(-120.0, 1.0, 0.5), (Color{0, 0, 255, 255}));

    auto decls = parse_inline_style(
        "color: rgb(255, 128, 0); background-color: rgba(100%, 0%, 0%, 0.5); "
        "border-top-color: hsl(240, 100%, 50%);");
    CHECK_EQ(decls.size(), size_t{3});
    CHECK_EQ(toy::css::get<Color>(decls[0].value), (Color{255, 128, 0, 255}));
    CHECK_EQ(toy::css::get<Color>(decls[1].value), (Color{255, 0, 0, 128}));
    CHECK_EQ(toy::css::get<Color>(decls[2].value), (Color{0, 0, 255, 255}));
}

TEST_CASE("css: An+B micro-syntax") {
    CHECK(parse_an_plus_b("odd")->matches(1));
    CHECK(!parse_an_plus_b("odd")->matches(2));
    CHECK(parse_an_plus_b("even")->matches(2));
    CHECK(parse_an_plus_b("2n + 1")->matches(5));
    CHECK(!parse_an_plus_b("2n+1")->matches(4));
    CHECK(parse_an_plus_b("-n+3")->matches(1));
    CHECK(parse_an_plus_b("-n+3")->matches(3));
    CHECK(!parse_an_plus_b("-n+3")->matches(4));
    CHECK(parse_an_plus_b("n")->matches(1));
    CHECK(!parse_an_plus_b("n")->matches(0));
    CHECK(parse_an_plus_b("3")->matches(3));
    CHECK(!parse_an_plus_b("2x+1").has_value());
}

TEST_CASE("css: specificity ordering across type/class/id/attr/pseudo and :is/:not/:where") {
    auto spec_of_sel = [](std::string_view s) {
        auto list = parse_selectors(s);
        if (!list || list->empty()) throw std::runtime_error("selector parse failed");
        return (*list)[0].specificity;
    };
    CHECK_EQ(spec_of_sel("*"), (Specificity{0, 0, 0}));
    CHECK_EQ(spec_of_sel("li"), (Specificity{0, 0, 1}));
    CHECK_EQ(spec_of_sel("ul li"), (Specificity{0, 0, 2}));
    CHECK_EQ(spec_of_sel(".card"), (Specificity{0, 1, 0}));
    CHECK_EQ(spec_of_sel("[type='text']"), (Specificity{0, 1, 0}));
    CHECK_EQ(spec_of_sel("li:first-child"), (Specificity{0, 1, 1}));
    CHECK_EQ(spec_of_sel("#main .card li:hover"), (Specificity{1, 2, 1}));
    CHECK_EQ(spec_of_sel(":where(#main .card) li"), (Specificity{0, 0, 1}));
    CHECK_EQ(spec_of_sel(":is(#main, .card)"), (Specificity{1, 0, 0}));
    CHECK_EQ(spec_of_sel("p:not(.muted, #hero)"), (Specificity{1, 0, 1}));
    CHECK(spec_of_sel("#a") > spec_of_sel(".b.c.d.e.f"));
    CHECK(spec_of_sel(".a") > spec_of_sel("div p span a b i"));
}

TEST_CASE("css: complex selector combinators and attribute operators") {
    auto list = parse_selectors("div.card > p + a[href^='https' i] ~ span:not(.muted)");
    CHECK(list.has_value());
    CHECK_EQ(list->size(), size_t{1});
    const auto& sel = (*list)[0];
    CHECK_EQ(sel.compounds.size(), size_t{4});
    CHECK_EQ(sel.combinators.size(), size_t{3});
    CHECK(sel.combinators[0] == Combinator::kChild);
    CHECK(sel.combinators[1] == Combinator::kNextSibling);
    CHECK(sel.combinators[2] == Combinator::kSubsequentSibling);
    const auto& attr = std::get<AttributeSelector>(sel.compounds[2].parts[1]);
    CHECK(attr.op == AttrOp::kPrefix);
    CHECK(attr.case_insensitive);
    CHECK_EQ(attr.value, "https");

    // An+B inside selectors across all tokenizer splits (CSS Syntax §5).
    for (std::string_view nth : {"2n+1", "2n + 1", "2n +1", "2n+ 1", "odd", "even",
                                 "n-1", "-n+3", "3n-2", "4", "n"}) {
        const std::string sel_src = "li:nth-child(" + std::string(nth) + "):not(.disabled)";
        auto parsed = parse_selectors(sel_src);
        CHECK(parsed.has_value());
    }
    CHECK(!parse_selectors("li:nth-child(2x+1)").has_value());

    // Syntax errors: trailing combinator, double dot, invalid #123 id
    CHECK(!parse_selectors("div >").has_value());
    CHECK(!parse_selectors("p..cls").has_value());
    CHECK(!parse_selectors("#123").has_value());
}

TEST_CASE("css: shorthand expansion margin/padding/border/background/font") {
    auto decls = parse_inline_style(
        "margin: 10px 20px; padding: 1px 2px 3px; border: 2px solid #333; "
        "background: #f0f0f0 url(bg.png) no-repeat center; "
        "font: italic bold 16px/1.5 'Helvetica Neue', sans-serif; "
        "font-family: Times New Roman, serif;");

    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kMarginTop)->value).value, 10.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kMarginRight)->value).value, 20.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kMarginBottom)->value).value, 10.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kMarginLeft)->value).value, 20.0);

    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kPaddingTop)->value).value, 1.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kPaddingRight)->value).value, 2.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kPaddingBottom)->value).value, 3.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kPaddingLeft)->value).value, 2.0);

    CHECK(find_decl(decls, PropertyId::kBorderLeftWidth) != nullptr);
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kBorderBottomStyle)->value, "solid"));
    CHECK_EQ(toy::css::get<Color>(find_decl(decls, PropertyId::kBorderRightColor)->value),
             (Color{0x33, 0x33, 0x33, 255}));
    CHECK_EQ(toy::css::get<Color>(find_decl(decls, PropertyId::kBackgroundColor)->value),
             (Color{0xf0, 0xf0, 0xf0, 255}));

    // Font shorthand then later font-family longhand: 2 font-family entries exist;
    // verify the first shorthand expanded size/line-height/weight/style.
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kFontStyle)->value, "italic"));
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kFontWeight)->value, "bold"));
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kFontSize)->value).value, 16.0);
    CHECK_EQ(toy::css::get<Number>(find_decl(decls, PropertyId::kLineHeight)->value).value, 1.5);

    // Last font-family is "Times New Roman", serif.
    const Declaration* last_ff = nullptr;
    for (const auto& d : decls) {
        if (d.id == PropertyId::kFontFamily) last_ff = &d;
    }
    const auto& ff_list = toy::css::get<ListValue>(last_ff->value);
    CHECK_EQ(ff_list.items.size(), size_t{2});
    CHECK_EQ(toy::css::get<StringValue>(ff_list.items[0]).value, "times new roman");
    CHECK_EQ(toy::css::get<StringValue>(ff_list.items[1]).value, "serif");
}

TEST_CASE("css: border partial shorthand supplies spec defaults") {
    auto decls = parse_inline_style("border-left: solid;");
    CHECK_EQ(decls.size(), size_t{3});
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kBorderLeftWidth)->value, "medium"));
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kBorderLeftStyle)->value, "solid"));
    CHECK(is_css_keyword(find_decl(decls, PropertyId::kBorderLeftColor)->value, "currentcolor"));
}

TEST_CASE("css: important flag and invalid value rejection") {
    auto decls = parse_inline_style(
        "color: RED ! IMPORTANT; width: -5px; height: 10foo; padding: auto; "
        "opacity: 2; margin: -4px auto !important; --Brand-Color: #123456;");
    CHECK(find_decl(decls, PropertyId::kWidth) == nullptr);
    CHECK(find_decl(decls, PropertyId::kHeight) == nullptr);
    CHECK(find_decl(decls, PropertyId::kPaddingTop) == nullptr);
    CHECK(find_decl(decls, PropertyId::kOpacity) == nullptr);

    const auto* color = find_decl(decls, PropertyId::kColor);
    CHECK(color && color->important);
    CHECK_EQ(toy::css::get<Color>(color->value), (Color{255, 0, 0, 255}));
    const auto* mt = find_decl(decls, PropertyId::kMarginTop);
    CHECK(mt && mt->important);
    CHECK_EQ(toy::css::get<Length>(mt->value).value, -4.0);

    const Declaration* custom = nullptr;
    for (const auto& d : decls) {
        if (d.id == PropertyId::kCustomProperty) custom = &d;
    }
    CHECK(custom != nullptr);
    CHECK_EQ(custom->custom_name, "--Brand-Color");
}

TEST_CASE("css: calc() constant folding with operator precedence") {
    auto decls = parse_inline_style(
        "width: calc(100px - 2 * 8px); height: calc(10px + 5px * 2); "
        "margin-top: calc(10px / 0); max-width: calc(50% - 8px);");
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kWidth)->value).value, 84.0);
    CHECK_EQ(toy::css::get<Length>(find_decl(decls, PropertyId::kHeight)->value).value, 20.0);
    CHECK(find_decl(decls, PropertyId::kMarginTop) == nullptr);  // div by zero invalid
    CHECK(find_decl(decls, PropertyId::kMaxWidth) != nullptr);   // mixed %/px kept unresolved
}

TEST_CASE("css: declaration error recovery preserves subsequent declarations and rules") {
    Stylesheet sheet = parse_css(
        "a { color: red; broken!!; width: 10px; padding: 4px } "
        "p, ???bad { color: green; } "
        "q { height: 20px; } "
        "r { content: '}' ; margin: 1px; }");
    auto active = collect_active_rules(sheet, 0, 800, 600);
    CHECK_EQ(active.size(), size_t{3});  // a, q, r (p rule dropped due to bad selector)
    CHECK(find_decl(active[0].rule->declarations, PropertyId::kColor) != nullptr);
    CHECK(find_decl(active[0].rule->declarations, PropertyId::kWidth) != nullptr);
    CHECK(find_decl(active[0].rule->declarations, PropertyId::kPaddingTop) != nullptr);
    CHECK(find_decl(active[1].rule->declarations, PropertyId::kHeight) != nullptr);
    CHECK(find_decl(active[2].rule->declarations, PropertyId::kMarginTop) != nullptr);
}

TEST_CASE("css: @media evaluation (px, em=16px, not, print) and rule flattening order") {
    Stylesheet sheet = parse_css(
        "p { color: black; } "
        "@media screen and (max-width: 600px) { p { color: blue; } } "
        "@media (min-width: 40em) { p { color: red; } } "
        "@media print { p { color: green; } } "
        "@media not print { p { font-size: 18px; } }");

    auto narrow = collect_active_rules(sheet, 0, 500, 600);
    CHECK_EQ(narrow.size(), size_t{3});  // base + max-width:600 + not print (min 640 & print fail)
    auto wide = collect_active_rules(sheet, 0, 1024, 768);
    CHECK_EQ(wide.size(), size_t{3});    // base + min-width:40em (640px) + not print
    // Verify colors in order for wide: black then red; and font-size 18px.
    CHECK_EQ(toy::css::get<Color>(wide[0].rule->declarations[0].value), (Color{0, 0, 0, 255}));
    CHECK_EQ(toy::css::get<Color>(wide[1].rule->declarations[0].value), (Color{255, 0, 0, 255}));
    CHECK_EQ(toy::css::get<Length>(wide[2].rule->declarations[0].value).value, 18.0);
    CHECK(wide[2].cascade_order > wide[1].cascade_order);
}

TEST_CASE("css: every prefix of a stylesheet parses without crashing") {
    const std::string src =
        "@import 'base.css';\n"
        "/* header */ :root { --accent: #09f; }\n"
        "div.app > ul li:nth-child(2n+1):not(.off) { margin: 8px 12px; border: 1px dashed #ccc; }\n"
        "@media screen and (min-width: 768px) { .grid { width: calc(100% - 32px); } }\n"
        "a:hover::after { content: \" }\"; background: rgba(0,0,0,.5) url(x.png); }\n"
        "broken { color: ; padding: auto;; font: bold 14px/1.2 Inter, sans-serif; }";
    for (size_t len = 0; len <= src.size(); ++len) {
        Stylesheet sheet = parse_css(std::string_view(src).substr(0, len));
        (void)stylesheet_to_debug_string(sheet);
        (void)collect_active_rules(sheet, 0, 800, 600);
    }
    CHECK(true);
}

TEST_CASE("css: CSS number conversion is bit-identical to std::from_chars (incl. NDK strtod_l path)") {
    // Desktop libstdc++ provides the std::from_chars oracle. The engine path routes through
    // util::parse_css_number_exact: std::from_chars normally, or the strtod_l("C") path when
    // built with Android NDK <= r27 / -DTOY_FORCE_FALLBACK_FROM_CHARS=1.
    auto oracle_bits = [](std::string_view lit) -> uint64_t {
        if (!lit.empty() && lit.front() == '+') lit.remove_prefix(1);
        double v = 0.0;
        const auto [ptr, ec] = std::from_chars(lit.data(), lit.data() + lit.size(), v);
        if (ec != std::errc{} || ptr != lit.data() + lit.size() || !std::isfinite(v)) v = 0.0;
        return std::bit_cast<uint64_t>(v);
    };
    auto engine_bits = [](std::string_view lit) -> uint64_t {
        double direct = -123.0;
        const bool ok = toy::util::parse_css_number_exact(
            (!lit.empty() && lit.front() == '+') ? lit.substr(1) : lit, direct);
        if (!ok) direct = 0.0;
        CssTokenizer tz(lit);
        const CssToken tok = tz.next();
        CHECK(tok.kind == CssTokenKind::kNumber);
        CHECK_EQ(std::bit_cast<uint64_t>(direct), std::bit_cast<uint64_t>(tok.number));
        return std::bit_cast<uint64_t>(tok.number);
    };

    const std::vector<std::string> edge = {
        "0", "-0", "+0", "0.0", "-0.000", "1", "-1", "+1.5", ".5", "-.25", "0.1", "0.2", "0.3",
        "3.14159265358979323846264338327950288", "1e0", "1E+10", "1e-10",
        "1234567890123456789012345", "9007199254740991", "9007199254740993", "9007199254740995",
        "1e308", "1.7976931348623157e308", "1.7976931348623158e308", "1.7976931348623159e308",
        "1e309", "-1e309", "2.2250738585072014e-308", "2.2250738585072011e-308",
        "4.9406564584124654e-324", "2.4703282292062327e-324", "2.4703282292062328e-324",
        "1e-323", "1e-320", "-1e-320", "1e-324", "-1e-324", "1e-400", "-1e-400", "0e-400",
        "-0e-400", "0e400", "-0e400", "0.000000000000000000000000000000000001",
    };
    for (const auto& lit : edge) {
        CHECK_EQ(engine_bits(lit), oracle_bits(lit));
    }

    uint64_t state = 0x9E3779B97F4A7C15ULL;
    auto next_u64 = [&]() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return state * 2685821657736338717ULL;
    };
    size_t mismatches = 0;
    for (int iter = 0; iter < 4000; ++iter) {
        std::string lit;
        const uint64_t sign = next_u64() % 3;
        if (sign == 1) lit.push_back('-');
        else if (sign == 2) lit.push_back('+');
        const int digits = 1 + static_cast<int>(next_u64() % 24);
        const int dot = static_cast<int>(next_u64() % static_cast<uint64_t>(digits + 1));
        for (int d = 0; d < digits; ++d) {
            if (d == dot && dot > 0 && dot < digits) lit.push_back('.');
            char c = static_cast<char>('0' + (next_u64() % 10));
            if (d == 0 && dot != 0) c = static_cast<char>('1' + (next_u64() % 9));
            lit.push_back(c);
        }
        if (dot == 0) lit.insert(lit.begin() + ((sign != 0) ? 1 : 0), '.');
        if (next_u64() & 1) {
            lit.push_back((next_u64() & 1) ? 'e' : 'E');
            const int exp_val = static_cast<int>(next_u64() % 641) - 340;
            if (exp_val >= 0 && (next_u64() & 1)) lit.push_back('+');
            lit += std::to_string(exp_val);
        }
        if (engine_bits(lit) != oracle_bits(lit)) ++mismatches;
    }
    CHECK_EQ(mismatches, size_t{0});
}

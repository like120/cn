#include "toy/css/property.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "toy/util/string.hpp"

namespace toy::css {

namespace {

using VC = ValueClass;
using P = PropertyId;

constexpr std::array<PropertySpec, static_cast<size_t>(P::kCount)> kSpecs = {{
    {P::kInvalid, "", false, VC::kAny},
    {P::kColor, "color", true, VC::kColor},
    {P::kBackgroundColor, "background-color", false, VC::kColor},
    {P::kDisplay, "display", false, VC::kDisplay},
    {P::kWidth, "width", false, VC::kLengthOrAuto},
    {P::kHeight, "height", false, VC::kLengthOrAuto},
    {P::kMinWidth, "min-width", false, VC::kNonNegativeLength},
    {P::kMaxWidth, "max-width", false, VC::kLengthOrNone},
    {P::kMinHeight, "min-height", false, VC::kNonNegativeLength},
    {P::kMaxHeight, "max-height", false, VC::kLengthOrNone},
    {P::kMarginTop, "margin-top", false, VC::kMargin},
    {P::kMarginRight, "margin-right", false, VC::kMargin},
    {P::kMarginBottom, "margin-bottom", false, VC::kMargin},
    {P::kMarginLeft, "margin-left", false, VC::kMargin},
    {P::kPaddingTop, "padding-top", false, VC::kNonNegativeLength},
    {P::kPaddingRight, "padding-right", false, VC::kNonNegativeLength},
    {P::kPaddingBottom, "padding-bottom", false, VC::kNonNegativeLength},
    {P::kPaddingLeft, "padding-left", false, VC::kNonNegativeLength},
    {P::kBorderTopWidth, "border-top-width", false, VC::kBorderWidth},
    {P::kBorderRightWidth, "border-right-width", false, VC::kBorderWidth},
    {P::kBorderBottomWidth, "border-bottom-width", false, VC::kBorderWidth},
    {P::kBorderLeftWidth, "border-left-width", false, VC::kBorderWidth},
    {P::kBorderTopStyle, "border-top-style", false, VC::kBorderStyle},
    {P::kBorderRightStyle, "border-right-style", false, VC::kBorderStyle},
    {P::kBorderBottomStyle, "border-bottom-style", false, VC::kBorderStyle},
    {P::kBorderLeftStyle, "border-left-style", false, VC::kBorderStyle},
    {P::kBorderTopColor, "border-top-color", false, VC::kColor},
    {P::kBorderRightColor, "border-right-color", false, VC::kColor},
    {P::kBorderBottomColor, "border-bottom-color", false, VC::kColor},
    {P::kBorderLeftColor, "border-left-color", false, VC::kColor},
    {P::kFontSize, "font-size", true, VC::kFontSize},
    {P::kFontFamily, "font-family", true, VC::kFontFamily},
    {P::kFontWeight, "font-weight", true, VC::kFontWeight},
    {P::kFontStyle, "font-style", true, VC::kFontStyle},
    {P::kLineHeight, "line-height", true, VC::kLineHeight},
    {P::kTextAlign, "text-align", true, VC::kTextAlign},
    {P::kTextDecorationLine, "text-decoration-line", false, VC::kTextDecoration},
    {P::kBoxSizing, "box-sizing", false, VC::kBoxSizing},
    {P::kWhiteSpace, "white-space", true, VC::kWhiteSpace},
    {P::kVerticalAlign, "vertical-align", false, VC::kVerticalAlign},
    {P::kVisibility, "visibility", true, VC::kVisibility},
    {P::kOpacity, "opacity", false, VC::kOpacity},
    {P::kListStyleType, "list-style-type", true, VC::kListStyleType},
    {P::kCustomProperty, "--*", true, VC::kAny},
}};

consteval auto make_sorted_name_indices() {
    constexpr size_t kN = static_cast<size_t>(P::kCustomProperty);
    std::array<uint8_t, kN - 1> order{};
    for (size_t i = 1; i < kN; ++i) {
        if (static_cast<size_t>(kSpecs[i].id) != i) throw "enum order mismatch";
        order[i - 1] = static_cast<uint8_t>(i);
    }
    // Insertion sort at compile time over ~42 entries.
    for (size_t i = 1; i < order.size(); ++i) {
        const uint8_t key = order[i];
        size_t j = i;
        while (j > 0 && kSpecs[order[j - 1]].name > kSpecs[key].name) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = key;
    }
    return order;
}
constexpr auto kSortedIndices = make_sorted_name_indices();

bool one_of(const CssValue& v, std::initializer_list<std::string_view> words) {
    const auto* kw = toy::css::get_if<Keyword>(&v);
    if (!kw) return false;
    for (std::string_view w : words) {
        if (kw->name == w) return true;
    }
    return false;
}

bool is_unresolved_calc(const CssValue& v) {
    // Mixed-unit calc() (e.g. calc(50% - 16px)) is resolved at used-value time.
    const auto* fn = toy::css::get_if<FunctionValue>(&v);
    return fn && fn->name == "calc" && !fn->raw_text.empty();
}

bool is_non_negative_length(const CssValue& v) {
    if (const auto* len = toy::css::get_if<Length>(&v)) return len->value >= 0.0;
    if (const auto* pct = toy::css::get_if<Percentage>(&v)) return pct->value >= 0.0;
    if (const auto* num = toy::css::get_if<Number>(&v)) return num->value == 0.0;
    return is_unresolved_calc(v);
}

bool is_signed_length(const CssValue& v) {
    if (toy::css::holds_alternative<Length>(v) || toy::css::holds_alternative<Percentage>(v)) return true;
    if (const auto* num = toy::css::get_if<Number>(&v)) return num->value == 0.0;
    return is_unresolved_calc(v);
}

}  // namespace

const PropertySpec* find_property(std::string_view lowercase_name) {
    if (lowercase_name.size() > 2 && lowercase_name.substr(0, 2) == "--") {
        return &kSpecs[static_cast<size_t>(P::kCustomProperty)];
    }
    auto it = std::lower_bound(kSortedIndices.begin(), kSortedIndices.end(), lowercase_name,
                               [](uint8_t idx, std::string_view name) {
                                   return kSpecs[idx].name < name;
                               });
    if (it == kSortedIndices.end() || kSpecs[*it].name != lowercase_name) return nullptr;
    return &kSpecs[*it];
}

const PropertySpec& spec_of(PropertyId id) {
    return kSpecs[static_cast<size_t>(id)];
}

bool is_global_keyword(const CssValue& v) {
    return one_of(v, {"inherit", "initial", "unset", "revert"});
}

std::optional<Color> resolve_concrete_color(const CssValue& value) {
    if (const auto* c = toy::css::get_if<Color>(&value)) return *c;
    if (const auto* kw = toy::css::get_if<Keyword>(&value)) {
        if (!kw->name.empty() && kw->name.front() == '#') return parse_hex_color(kw->name);
        return parse_named_color(kw->name);
    }
    return std::nullopt;
}

namespace {

bool contains_var_function(const CssValue& v) {
    if (const auto* fn = toy::css::get_if<FunctionValue>(&v)) {
        if (fn->name == "var") return true;
        if (fn->raw_text.find("var(") != std::string::npos) return true;
        for (const auto& a : fn->args) {
            if (contains_var_function(a)) return true;
        }
    }
    if (const auto* list = toy::css::get_if<ListValue>(&v)) {
        for (const auto& item : list->items) {
            if (contains_var_function(item)) return true;
        }
    }
    return false;
}

}  // namespace

bool validate_value(PropertyId id, const CssValue& v) {
    if (is_global_keyword(v)) return true;
    // CSS Custom Properties 1 §3.2: a declaration containing var() is presumed
    // valid at parse time and checked only after substitution at computed-value time.
    if (contains_var_function(v)) return true;
    const VC vc = spec_of(id).value_class;
    switch (vc) {
        case VC::kColor:
            return resolve_concrete_color(v).has_value() || one_of(v, {"currentcolor"});
        case VC::kDisplay:
            return one_of(v, {"none", "block", "inline", "inline-block", "list-item", "flow-root",
                              "flex", "inline-flex", "grid", "inline-grid", "table", "table-row",
                              "table-cell", "contents"});
        case VC::kLengthOrAuto:
            return is_non_negative_length(v) || one_of(v, {"auto"});
        case VC::kLengthOrNone:
            return is_non_negative_length(v) || one_of(v, {"none"});
        case VC::kMargin:
            return is_signed_length(v) || one_of(v, {"auto"});
        case VC::kNonNegativeLength:
            return is_non_negative_length(v);
        case VC::kBorderWidth:
            return is_non_negative_length(v) || one_of(v, {"thin", "medium", "thick"});
        case VC::kBorderStyle:
            return one_of(v, {"none", "hidden", "solid", "dashed", "dotted", "double", "groove",
                              "ridge", "inset", "outset"});
        case VC::kFontSize:
            return is_non_negative_length(v) ||
                   one_of(v, {"xx-small", "x-small", "small", "medium", "large", "x-large",
                              "xx-large", "xxx-large", "smaller", "larger"});
        case VC::kFontFamily: {
            const auto* list = toy::css::get_if<ListValue>(&v);
            if (list) return list->comma_separated && !list->items.empty();
            return toy::css::holds_alternative<StringValue>(v) || toy::css::holds_alternative<Keyword>(v);
        }
        case VC::kFontWeight:
            if (one_of(v, {"normal", "bold", "bolder", "lighter"})) return true;
            if (const auto* num = toy::css::get_if<Number>(&v)) {
                return num->value >= 1.0 && num->value <= 1000.0;
            }
            return false;
        case VC::kFontStyle:
            return one_of(v, {"normal", "italic", "oblique"});
        case VC::kLineHeight:
            if (one_of(v, {"normal"}) || is_non_negative_length(v)) return true;
            if (const auto* num = toy::css::get_if<Number>(&v)) return num->value >= 0.0;
            return false;
        case VC::kTextAlign:
            return one_of(v, {"left", "right", "center", "justify", "start", "end"});
        case VC::kTextDecoration:
            if (const auto* list = toy::css::get_if<ListValue>(&v)) {
                if (list->comma_separated || list->items.empty()) return false;
                for (const auto& item : list->items) {
                    if (!validate_value(id, item)) return false;
                }
                return true;
            }
            return one_of(v, {"none", "underline", "overline", "line-through"});
        case VC::kBoxSizing:
            return one_of(v, {"content-box", "border-box"});
        case VC::kWhiteSpace:
            return one_of(v, {"normal", "pre", "nowrap", "pre-wrap", "pre-line", "break-spaces"});
        case VC::kVerticalAlign:
            return is_signed_length(v) ||
                   one_of(v, {"baseline", "sub", "super", "top", "text-top", "middle", "bottom",
                              "text-bottom"});
        case VC::kVisibility:
            return one_of(v, {"visible", "hidden", "collapse"});
        case VC::kOpacity:
            if (const auto* num = toy::css::get_if<Number>(&v)) {
                return num->value >= 0.0 && num->value <= 1.0;
            }
            if (const auto* pct = toy::css::get_if<Percentage>(&v)) {
                return pct->value >= 0.0 && pct->value <= 100.0;
            }
            return false;
        case VC::kListStyleType:
            return one_of(v, {"disc", "circle", "square", "decimal", "decimal-leading-zero",
                              "lower-roman", "upper-roman", "lower-alpha", "upper-alpha", "none"});
        case VC::kAny:
            return true;
    }
    return false;
}

}  // namespace toy::css

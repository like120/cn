// Shared CSS property registry: single source of truth for property names,
// inheritance behavior (CSS2.2 / MDN), and value validation. Used by both the
// CSS parser (Phase 3) and the style resolver (Phase 4).
#pragma once

#include <cstdint>
#include <string_view>

#include "toy/css/value.hpp"

namespace toy::css {

enum class PropertyId : uint16_t {
    kInvalid = 0,
    kColor,
    kBackgroundColor,
    kDisplay,
    kWidth,
    kHeight,
    kMinWidth,
    kMaxWidth,
    kMinHeight,
    kMaxHeight,
    kMarginTop,
    kMarginRight,
    kMarginBottom,
    kMarginLeft,
    kPaddingTop,
    kPaddingRight,
    kPaddingBottom,
    kPaddingLeft,
    kBorderTopWidth,
    kBorderRightWidth,
    kBorderBottomWidth,
    kBorderLeftWidth,
    kBorderTopStyle,
    kBorderRightStyle,
    kBorderBottomStyle,
    kBorderLeftStyle,
    kBorderTopColor,
    kBorderRightColor,
    kBorderBottomColor,
    kBorderLeftColor,
    kFontSize,
    kFontFamily,
    kFontWeight,
    kFontStyle,
    kLineHeight,
    kTextAlign,
    kTextDecorationLine,
    kBoxSizing,
    kWhiteSpace,
    kVerticalAlign,
    kVisibility,
    kOpacity,
    kListStyleType,
    kCustomProperty,  // --* custom properties (inherited by default)
    kCount,
};

enum class ValueClass : uint16_t {
    kColor,
    kDisplay,
    kLengthOrAuto,       // non-negative length/% or auto
    kLengthOrNone,       // non-negative length/% or none (max-width/max-height)
    kMargin,             // signed length/% or auto
    kNonNegativeLength,  // non-negative length/% or 0
    kBorderWidth,        // non-negative length or thin|medium|thick
    kBorderStyle,
    kFontSize,
    kFontFamily,
    kFontWeight,
    kFontStyle,
    kLineHeight,
    kTextAlign,
    kTextDecoration,
    kBoxSizing,
    kWhiteSpace,
    kVerticalAlign,
    kVisibility,
    kOpacity,
    kListStyleType,
    kAny,
};

struct PropertySpec {
    PropertyId id;
    std::string_view name;
    bool inherited;
    ValueClass value_class;
};

const PropertySpec* find_property(std::string_view lowercase_name);
const PropertySpec& spec_of(PropertyId id);

bool is_global_keyword(const CssValue& v);  // inherit | initial | unset | revert
bool validate_value(PropertyId id, const CssValue& value);
// Attempts to interpret `value` as a concrete Color (named keyword / transparent
// / hash / rgb()/hsl()). Returns nullopt for currentcolor or non-colors.
std::optional<Color> resolve_concrete_color(const CssValue& value);

}  // namespace toy::css

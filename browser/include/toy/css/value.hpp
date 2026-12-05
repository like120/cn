// Phase 3 — CSS component values, lengths, and colors (CSS Values 3/4, Color 4).
#pragma once

#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace toy::css {

struct Color {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;

    static constexpr Color transparent() { return Color{0, 0, 0, 0}; }
    static constexpr Color black() { return Color{0, 0, 0, 255}; }
    bool is_transparent() const { return a == 0; }
    bool operator==(const Color&) const = default;
};

enum class LengthUnit {
    kPx,
    kEm,
    kRem,
    kVw,
    kVh,
    kVmin,
    kVmax,
    kPt,
    kPc,
    kCm,
    kMm,
    kIn,
};

struct Length {
    double value = 0.0;
    LengthUnit unit = LengthUnit::kPx;
    bool operator==(const Length&) const = default;
};

struct Keyword {
    std::string name;  // ASCII-lowercased
    bool operator==(const Keyword&) const = default;
};

struct Percentage {
    double value = 0.0;  // 50 for "50%"
    bool operator==(const Percentage&) const = default;
};

struct Number {
    double value = 0.0;
    bool operator==(const Number&) const = default;
};

struct StringValue {
    std::string value;
    bool operator==(const StringValue&) const = default;
};

struct CssValue;

// std::vector<T> supports incomplete T (C++17), allowing recursive value trees.
struct ListValue {
    std::vector<CssValue> items;
    bool comma_separated = false;
    // Declared before CssValue so std::variant's operator== is reachable at the point of
    // instantiation under both libstdc++ and LLVM libc++ (defined after CssValue below).
    bool operator==(const ListValue& other) const;
};

struct FunctionValue {
    std::string name;            // e.g. "calc", "var", "url" (unknown funcs preserved)
    std::vector<CssValue> args;  // reserved for parsed args
    std::string raw_text;        // raw inner source (used by url() and fallback)
    bool operator==(const FunctionValue& other) const;
};

// Recursive sum type wrapping std::variant with zero heap indirection.
struct CssValue {
    using Storage =
        std::variant<Keyword, Length, Percentage, Number, Color, StringValue, ListValue, FunctionValue>;
    Storage v;

    CssValue() : v(Keyword{"initial"}) {}
    template <typename T>
        requires std::is_constructible_v<Storage, T>
    CssValue(T&& value) : v(std::forward<T>(value)) {}

    bool operator==(const CssValue&) const = default;
};

inline bool ListValue::operator==(const ListValue& b) const {
    return comma_separated == b.comma_separated && items == b.items;
}
inline bool FunctionValue::operator==(const FunctionValue& b) const {
    return name == b.name && raw_text == b.raw_text && args == b.args;
}

template <typename T>
const T* get_if(const CssValue* val) {
    return val ? std::get_if<T>(&val->v) : nullptr;
}
template <typename T>
T* get_if(CssValue* val) {
    return val ? std::get_if<T>(&val->v) : nullptr;
}
template <typename T>
bool holds_alternative(const CssValue& val) {
    return std::holds_alternative<T>(val.v);
}
template <typename T>
const T& get(const CssValue& val) {
    return std::get<T>(val.v);
}
template <typename T>
T& get(CssValue& val) {
    return std::get<T>(val.v);
}

bool is_css_keyword(const CssValue& v, std::string_view name);
std::string value_to_string(const CssValue& v);

// Color parsing: #rgb, #rgba, #rrggbb, #rrggbbaa, rgb()/rgba(), hsl()/hsla(),
// all 148 CSS named colors, and "transparent".
std::optional<Color> parse_named_color(std::string_view name);
std::optional<Color> parse_hex_color(std::string_view text);  // with or without '#'
Color hsl_to_rgb(double h_deg, double s, double l, double alpha = 1.0);
std::string color_to_string(Color c);
inline std::ostream& operator<<(std::ostream& os, Color c) { return os << color_to_string(c); }

// Parse a single absolute/relative length or percentage from a trimmed string
// such as "12px", "1.5em", "0", "50%". Unitless non-zero numbers are rejected
// unless `allow_unitless` is set (used by line-height / flex-factor style props).
std::optional<LengthUnit> parse_length_unit(std::string_view unit);

}  // namespace toy::css

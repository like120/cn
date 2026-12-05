#include "toy/css/value.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "toy/util/string.hpp"

namespace toy::css {

namespace {

struct NamedColor {
    std::string_view name;
    uint32_t rgb;
};

// All 148 CSS Color 4 named colors, sorted lexicographically (ASCII lowercase).
constexpr NamedColor kNamedColors[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff},
    {"aquamarine", 0x7fffd4}, {"azure", 0xf0ffff}, {"beige", 0xf5f5dc},
    {"bisque", 0xffe4c4}, {"black", 0x000000}, {"blanchedalmond", 0xffebcd},
    {"blue", 0x0000ff}, {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a},
    {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00},
    {"chocolate", 0xd2691e}, {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed},
    {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c}, {"cyan", 0x00ffff},
    {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b},
    {"darkgray", 0xa9a9a9}, {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9},
    {"darkkhaki", 0xbdb76b}, {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f},
    {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc}, {"darkred", 0x8b0000},
    {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f}, {"darkslateblue", 0x483d8b},
    {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1},
    {"darkviolet", 0x9400d3}, {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff},
    {"dimgray", 0x696969}, {"dimgrey", 0x696969}, {"dodgerblue", 0x1e90ff},
    {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22},
    {"fuchsia", 0xff00ff}, {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff},
    {"gold", 0xffd700}, {"goldenrod", 0xdaa520}, {"gray", 0x808080},
    {"green", 0x008000}, {"greenyellow", 0xadff2f}, {"grey", 0x808080},
    {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c},
    {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c},
    {"lavender", 0xe6e6fa}, {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00},
    {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6}, {"lightcoral", 0xf08080},
    {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3},
    {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3}, {"lightpink", 0xffb6c1},
    {"lightsalmon", 0xffa07a}, {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa},
    {"lightslategray", 0x778899}, {"lightslategrey", 0x778899}, {"lightsteelblue", 0xb0c4de},
    {"lightyellow", 0xffffe0}, {"lime", 0x00ff00}, {"limegreen", 0x32cd32},
    {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000},
    {"mediumaquamarine", 0x66cdaa}, {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3},
    {"mediumpurple", 0x9370db}, {"mediumseagreen", 0x3cb371}, {"mediumslateblue", 0x7b68ee},
    {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc}, {"mediumvioletred", 0xc71585},
    {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1},
    {"moccasin", 0xffe4b5}, {"navajowhite", 0xffdead}, {"navy", 0x000080},
    {"oldlace", 0xfdf5e6}, {"olive", 0x808000}, {"olivedrab", 0x6b8e23},
    {"orange", 0xffa500}, {"orangered", 0xff4500}, {"orchid", 0xda70d6},
    {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
    {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9},
    {"peru", 0xcd853f}, {"pink", 0xffc0cb}, {"plum", 0xdda0dd},
    {"powderblue", 0xb0e0e6}, {"purple", 0x800080}, {"rebeccapurple", 0x663399},
    {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1},
    {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460},
    {"seagreen", 0x2e8b57}, {"seashell", 0xfff5ee}, {"sienna", 0xa0522d},
    {"silver", 0xc0c0c0}, {"skyblue", 0x87ceeb}, {"slateblue", 0x6a5acd},
    {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c},
    {"teal", 0x008080}, {"thistle", 0xd8bfd8}, {"tomato", 0xff6347},
    {"turquoise", 0x40e0d0}, {"violet", 0xee82ee}, {"wheat", 0xf5deb3},
    {"white", 0xffffff}, {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00},
    {"yellowgreen", 0x9acd32},
};

consteval bool named_colors_sorted_and_complete() {
    static_assert(std::size(kNamedColors) == 148);
    for (size_t i = 1; i < std::size(kNamedColors); ++i) {
        if (kNamedColors[i - 1].name >= kNamedColors[i].name) return false;
    }
    return true;
}
static_assert(named_colors_sorted_and_complete());

uint8_t clamp_byte(double v) {
    if (!(v > 0.0)) return 0;  // also catches NaN
    if (v >= 255.0) return 255;
    return static_cast<uint8_t>(std::lround(v));
}

}  // namespace

bool is_css_keyword(const CssValue& v, std::string_view name) {
    const auto* kw = toy::css::get_if<Keyword>(&v);
    return kw && kw->name == name;
}

std::optional<Color> parse_named_color(std::string_view name) {
    if (util::ascii_iequals(name, "transparent")) return Color::transparent();
    const std::string lower = util::to_ascii_lower(name);
    auto it = std::lower_bound(std::begin(kNamedColors), std::end(kNamedColors), lower,
                               [](const NamedColor& c, const std::string& key) {
                                   return c.name < key;
                               });
    if (it == std::end(kNamedColors) || it->name != lower) return std::nullopt;
    return Color{static_cast<uint8_t>((it->rgb >> 16) & 0xFF),
                 static_cast<uint8_t>((it->rgb >> 8) & 0xFF),
                 static_cast<uint8_t>(it->rgb & 0xFF), 255};
}

std::optional<Color> parse_hex_color(std::string_view text) {
    if (!text.empty() && text.front() == '#') text.remove_prefix(1);
    for (char c : text) {
        if (util::hex_value(c) < 0) return std::nullopt;
    }
    auto nibble = [&](size_t i) { return static_cast<uint8_t>(util::hex_value(text[i])); };
    if (text.size() == 3 || text.size() == 4) {
        const uint8_t r = static_cast<uint8_t>(nibble(0) * 17);
        const uint8_t g = static_cast<uint8_t>(nibble(1) * 17);
        const uint8_t b = static_cast<uint8_t>(nibble(2) * 17);
        const uint8_t a = text.size() == 4 ? static_cast<uint8_t>(nibble(3) * 17) : 255;
        return Color{r, g, b, a};
    }
    if (text.size() == 6 || text.size() == 8) {
        auto byte = [&](size_t i) { return static_cast<uint8_t>(nibble(i) * 16 + nibble(i + 1)); };
        const uint8_t r = byte(0);
        const uint8_t g = byte(2);
        const uint8_t b = byte(4);
        const uint8_t a = text.size() == 8 ? byte(6) : 255;
        return Color{r, g, b, a};
    }
    return std::nullopt;
}

Color hsl_to_rgb(double h_deg, double s, double l, double alpha) {
    // CSS Color 4 §4.2: hue wraps mod 360; s and l clamp to [0, 1].
    h_deg = std::fmod(h_deg, 360.0);
    if (h_deg < 0.0) h_deg += 360.0;
    s = std::clamp(s, 0.0, 1.0);
    l = std::clamp(l, 0.0, 1.0);
    const double c = (1.0 - std::abs(2.0 * l - 1.0)) * s;
    const double hp = h_deg / 60.0;
    const double x = c * (1.0 - std::abs(std::fmod(hp, 2.0) - 1.0));
    double r1 = 0, g1 = 0, b1 = 0;
    if (hp < 1.0) { r1 = c; g1 = x; }
    else if (hp < 2.0) { r1 = x; g1 = c; }
    else if (hp < 3.0) { g1 = c; b1 = x; }
    else if (hp < 4.0) { g1 = x; b1 = c; }
    else if (hp < 5.0) { r1 = x; b1 = c; }
    else { r1 = c; b1 = x; }
    const double m = l - c / 2.0;
    return Color{clamp_byte((r1 + m) * 255.0), clamp_byte((g1 + m) * 255.0),
                 clamp_byte((b1 + m) * 255.0),
                 clamp_byte(std::clamp(alpha, 0.0, 1.0) * 255.0)};
}

std::string color_to_string(Color c) {
    char buf[32];
    if (c.a == 255) {
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", c.r, c.g, c.b);
    } else {
        std::snprintf(buf, sizeof(buf), "#%02x%02x%02x%02x", c.r, c.g, c.b, c.a);
    }
    return buf;
}

std::optional<LengthUnit> parse_length_unit(std::string_view unit) {
    if (unit == "px") return LengthUnit::kPx;
    if (unit == "em") return LengthUnit::kEm;
    if (unit == "rem") return LengthUnit::kRem;
    if (unit == "vw") return LengthUnit::kVw;
    if (unit == "vh") return LengthUnit::kVh;
    if (unit == "vmin") return LengthUnit::kVmin;
    if (unit == "vmax") return LengthUnit::kVmax;
    if (unit == "pt") return LengthUnit::kPt;
    if (unit == "pc") return LengthUnit::kPc;
    if (unit == "cm") return LengthUnit::kCm;
    if (unit == "mm") return LengthUnit::kMm;
    if (unit == "in") return LengthUnit::kIn;
    return std::nullopt;
}

std::string value_to_string(const CssValue& v) {
    std::ostringstream os;
    if (const auto* kw = toy::css::get_if<Keyword>(&v)) {
        return kw->name;
    }
    if (const auto* len = toy::css::get_if<Length>(&v)) {
        static constexpr std::string_view kUnits[] = {
            "px", "em", "rem", "vw", "vh", "vmin", "vmax", "pt", "pc", "cm", "mm", "in"};
        os << len->value << kUnits[static_cast<int>(len->unit)];
        return os.str();
    }
    if (const auto* pct = toy::css::get_if<Percentage>(&v)) {
        os << pct->value << "%";
        return os.str();
    }
    if (const auto* num = toy::css::get_if<Number>(&v)) {
        os << num->value;
        return os.str();
    }
    if (const auto* col = toy::css::get_if<Color>(&v)) {
        return color_to_string(*col);
    }
    if (const auto* str = toy::css::get_if<StringValue>(&v)) {
        return "\"" + str->value + "\"";
    }
    if (const auto* list = toy::css::get_if<ListValue>(&v)) {
        for (size_t i = 0; i < list->items.size(); ++i) {
            if (i > 0) os << (list->comma_separated ? ", " : " ");
            os << value_to_string(list->items[i]);
        }
        return os.str();
    }
    if (const auto* fn = toy::css::get_if<FunctionValue>(&v)) {
        os << fn->name << "(";
        if (!fn->raw_text.empty()) {
            os << fn->raw_text;
        } else {
            for (size_t i = 0; i < fn->args.size(); ++i) {
                if (i > 0 && !is_css_keyword(fn->args[i], ",")) os << " ";
                os << value_to_string(fn->args[i]);
            }
        }
        os << ")";
        return os.str();
    }
    return {};
}

}  // namespace toy::css

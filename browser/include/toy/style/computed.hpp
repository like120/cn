// Phase 4 — Computed style representation (CSS2.2 §6.1 / CSS Cascade).
//
// Computed values vs used values:
//   * em / rem / viewport units are absolutized to CSS px at computed-value time.
//   * Percentages on width/height/margin/padding REMAIN percentages at computed
//     value time and resolve against the containing block during layout (§10).
//   * font-size computes to absolute px; line-height:<number> computes to the
//     number itself so descendants multiply by their own font-size (§10.8.1).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "toy/util/string.hpp"

#include "toy/css/property.hpp"
#include "toy/css/value.hpp"

namespace toy::style {

enum class Display : uint8_t {
    kBlock,
    kInline,
    kInlineBlock,
    kListItem,
    kNone,
};

enum class BorderStyle : uint8_t {
    kNone,
    kHidden,
    kSolid,
    kDashed,
    kDotted,
    kDouble,
    kGroove,
    kRidge,
    kInset,
    kOutset,
};

enum class TextAlign : uint8_t { kLeft, kRight, kCenter, kJustify };
enum class BoxSizing : uint8_t { kContentBox, kBorderBox };
enum class WhiteSpace : uint8_t { kNormal, kPre, kNowrap, kPreWrap, kPreLine };
enum class FontStyle : uint8_t { kNormal, kItalic, kOblique };
enum class Visibility : uint8_t { kVisible, kHidden, kCollapse };
enum class ListStyleType : uint8_t {
    kDisc, kCircle, kSquare, kDecimal, kDecimalLeadingZero,
    kLowerRoman, kUpperRoman, kLowerAlpha, kUpperAlpha, kNone,
};

enum TextDecoration : uint8_t {
    kDecoNone = 0,
    kDecoUnderline = 1 << 0,
    kDecoOverline = 1 << 1,
    kDecoLineThrough = 1 << 2,
};

// Length-or-percentage-or-keyword computed size.
struct Size {
    enum class Kind : uint8_t { kAuto, kNone, kPx, kPercent, kCalc };
    Kind kind = Kind::kAuto;
    double value = 0.0;      // px for kPx; 0..100 for kPercent
    std::string calc_expr;   // inner expression when kCalc

    static constexpr Size auto_() { return Size{Kind::kAuto, 0.0, {}}; }
    static constexpr Size none() { return Size{Kind::kNone, 0.0, {}}; }
    static constexpr Size px(double v) { return Size{Kind::kPx, v, {}}; }
    static constexpr Size percent(double v) { return Size{Kind::kPercent, v, {}}; }
    static Size calc(std::string expr) { return Size{Kind::kCalc, 0.0, std::move(expr)}; }

    bool is_auto() const { return kind == Kind::kAuto; }
    bool is_none() const { return kind == Kind::kNone; }
    // Resolves against `percent_base` px when definite; returns `fallback` for auto/none.
    double resolve(double percent_base, double fallback) const;
    bool operator==(const Size&) const = default;
};

inline std::ostream& operator<<(std::ostream& os, const Size& s) {
    switch (s.kind) {
        case Size::Kind::kAuto: return os << "auto";
        case Size::Kind::kNone: return os << "none";
        case Size::Kind::kPx: return os << s.value << "px";
        case Size::Kind::kPercent: return os << s.value << "%";
        case Size::Kind::kCalc: return os << "calc(" << s.calc_expr << ")";
    }
    return os;
}

template <typename T>
struct Edges {
    T top{}, right{}, bottom{}, left{};
    bool operator==(const Edges&) const = default;
};

struct LineHeight {
    enum class Kind : uint8_t { kNormal, kMultiplier, kPx };
    Kind kind = Kind::kNormal;
    double value = 0.0;  // multiplier or px
    bool operator==(const LineHeight&) const = default;
};

// Copy-on-write font-family list (Phase 10.5): initial value {"DejaVu Sans", "sans-serif"}
// is represented by nullptr (zero heap allocation per ComputedStyle); inherited copies
// bump one atomic refcount, and equality checks pointer identity before element compare.
class FontFamilyList {
public:
    using Vec = std::vector<std::string>;
    FontFamilyList() = default;
    FontFamilyList(std::initializer_list<std::string> init)
        : ptr_(std::make_shared<Vec>(init)) {}
    explicit FontFamilyList(const Vec& v) : ptr_(std::make_shared<const Vec>(v)) {}
    explicit FontFamilyList(Vec&& v) : ptr_(std::make_shared<const Vec>(std::move(v))) {}
    explicit FontFamilyList(std::shared_ptr<const Vec> shared) : ptr_(std::move(shared)) {}

    const Vec& get() const noexcept {
        static const Vec kDefault{"DejaVu Sans", "sans-serif"};
        return ptr_ ? *ptr_ : kDefault;
    }
    std::shared_ptr<const Vec> shared() const noexcept {
        if (ptr_) return ptr_;
        // Non-owning shared_ptr over the process-lifetime default list so consumers that
        // distinguish null (their own default) from a concrete list still see DejaVu Sans.
        static const std::shared_ptr<const Vec> kDefaultShared(&get(), [](const Vec*) {});
        return kDefaultShared;
    }
    size_t size() const noexcept { return ptr_ ? ptr_->size() : 2; }
    bool empty() const noexcept { return size() == 0; }
    const std::string& operator[](size_t i) const noexcept { return get()[i]; }
    Vec::const_iterator begin() const noexcept { return get().begin(); }
    Vec::const_iterator end() const noexcept { return get().end(); }

    bool operator==(const FontFamilyList& o) const noexcept {
        return ptr_ == o.ptr_ || get() == o.get();
    }

private:
    std::shared_ptr<const Vec> ptr_;
};

using CustomPropertyMap =
    std::unordered_map<std::string, css::CssValue, util::TransparentStringHash, std::equal_to<>>;

struct ComputedStyle {
    Display display = Display::kInline;
    css::Color color = css::Color::black();
    css::Color background_color = css::Color::transparent();

    double font_size = 16.0;
    FontFamilyList font_families{};
    int font_weight = 400;
    FontStyle font_style = FontStyle::kNormal;
    LineHeight line_height{};

    TextAlign text_align = TextAlign::kLeft;
    uint8_t text_decoration = kDecoNone;
    BoxSizing box_sizing = BoxSizing::kContentBox;
    WhiteSpace white_space = WhiteSpace::kNormal;
    Visibility visibility = Visibility::kVisible;
    double opacity = 1.0;
    ListStyleType list_style_type = ListStyleType::kDisc;

    Size width = Size::auto_();
    Size height = Size::auto_();
    Size min_width = Size::px(0.0);
    Size max_width = Size::none();
    Size min_height = Size::px(0.0);
    Size max_height = Size::none();

    Edges<Size> margin{Size::px(0.0), Size::px(0.0), Size::px(0.0), Size::px(0.0)};
    Edges<Size> padding{Size::px(0.0), Size::px(0.0), Size::px(0.0), Size::px(0.0)};
    Edges<double> border_width{0.0, 0.0, 0.0, 0.0};  // used px (0 if style is none/hidden)
    Edges<BorderStyle> border_style{BorderStyle::kNone, BorderStyle::kNone,
                                    BorderStyle::kNone, BorderStyle::kNone};
    Edges<css::Color> border_color{css::Color::black(), css::Color::black(),
                                   css::Color::black(), css::Color::black()};
    Size vertical_align = Size::auto_();  // auto_() means baseline
    std::string vertical_align_keyword = "baseline";

    // Copy-on-write inherited custom properties (Phase 10.4): elements without their own
    // `--*` declarations share the parent's immutable map (one refcount bump, zero node
    // or string allocations). nullptr means empty.
    std::shared_ptr<const CustomPropertyMap> custom_properties;

    const CustomPropertyMap& custom_props() const {
        static const CustomPropertyMap kEmpty{};
        return custom_properties ? *custom_properties : kEmpty;
    }

    // Copies exactly the 10 inherited longhands (CSS2.2 / property.hpp `inherited` flags)
    // in their already-computed representation — no CssValue round-trip needed when a
    // child has no declaration for them.
    void copy_inherited_from(const ComputedStyle& p) {
        color = p.color;
        font_size = p.font_size;
        font_families = p.font_families;
        font_weight = p.font_weight;
        font_style = p.font_style;
        line_height = p.line_height;
        text_align = p.text_align;
        white_space = p.white_space;
        visibility = p.visibility;
        list_style_type = p.list_style_type;
        custom_properties = p.custom_properties;
    }

    bool is_block_level() const {
        return display == Display::kBlock || display == Display::kListItem;
    }
    bool is_inline_level() const {
        return display == Display::kInline || display == Display::kInlineBlock;
    }
};

// Exact comparison of every ComputedStyle input that layout reads. Shared by the
// full-rebuild diff (Tab) and in-place subtree restyle so new layout properties
// cannot be added to one path and forgotten in the other.
// Cheap scalar checks first; vector<string> font_families compared last.
inline bool same_text_layout_inputs(const ComputedStyle& a, const ComputedStyle& b) {
    return a.font_size == b.font_size && a.font_weight == b.font_weight &&
           a.font_style == b.font_style && a.line_height == b.line_height &&
           a.white_space == b.white_space && a.visibility == b.visibility &&
           a.font_families == b.font_families;
}

inline bool same_element_layout_inputs(const ComputedStyle& a, const ComputedStyle& b) {
    return a.display == b.display && a.font_size == b.font_size &&
           a.font_weight == b.font_weight && a.font_style == b.font_style &&
           a.line_height == b.line_height && a.text_align == b.text_align &&
           a.box_sizing == b.box_sizing && a.white_space == b.white_space &&
           a.visibility == b.visibility && a.width == b.width && a.height == b.height &&
           a.min_width == b.min_width && a.max_width == b.max_width &&
           a.min_height == b.min_height && a.max_height == b.max_height &&
           a.margin == b.margin && a.padding == b.padding &&
           a.border_width == b.border_width && a.border_style == b.border_style &&
           a.vertical_align == b.vertical_align &&
           a.vertical_align_keyword == b.vertical_align_keyword &&
           a.list_style_type == b.list_style_type && a.font_families == b.font_families;
}

// Specification initial value for each longhand (MDN / CSS2.2 property definitions).
css::CssValue initial_value(css::PropertyId id);
std::string computed_style_to_debug_string(const ComputedStyle& style);

}  // namespace toy::style

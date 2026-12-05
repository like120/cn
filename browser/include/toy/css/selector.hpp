// Phase 3 — CSS selectors & specificity (Selectors Level 3/4 subset).
#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace toy::css {

// (a, b, c) = (#ID, #class/attribute/pseudo-class, #type). Compared lexicographically.
struct Specificity {
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t c = 0;

    auto operator<=>(const Specificity&) const = default;
    Specificity& operator+=(const Specificity& other) {
        a += other.a;
        b += other.b;
        c += other.c;
        return *this;
    }
    Specificity operator+(const Specificity& other) const {
        Specificity out = *this;
        out += other;
        return out;
    }
    std::string to_string() const;
};

enum class AttrOp {
    kExists,     // [attr]
    kEquals,     // [attr=value]
    kIncludes,   // [attr~=value]  whitespace-separated word
    kDashMatch,  // [attr|=value]  exact or prefix followed by '-'
    kPrefix,     // [attr^=value]
    kSuffix,     // [attr$=value]
    kSubstring,  // [attr*=value]
};

struct TypeSelector {
    std::string tag;  // "*" for universal selector; lowercased otherwise
    bool operator==(const TypeSelector&) const = default;
};
struct IdSelector {
    std::string id;
    bool operator==(const IdSelector&) const = default;
};
struct ClassSelector {
    std::string name;
    bool operator==(const ClassSelector&) const = default;
};
struct AttributeSelector {
    std::string name;
    AttrOp op = AttrOp::kExists;
    std::string value;
    bool case_insensitive = false;  // [attr=value i]
    bool operator==(const AttributeSelector&) const = default;
};

struct AnPlusB {
    int a = 0;
    int b = 0;
    // CSS nth-child rule: n (1-based) matches iff n == a*k + b for some integer k >= 0.
    bool matches(int index_1based) const;
    bool operator==(const AnPlusB&) const = default;
};

std::optional<AnPlusB> parse_an_plus_b(std::string_view expr);

enum class PseudoKind {
    kFirstChild,
    kLastChild,
    kOnlyChild,
    kFirstOfType,
    kLastOfType,
    kOnlyOfType,
    kNthChild,
    kNthLastChild,
    kNthOfType,
    kRoot,
    kEmpty,
    kNot,
    kIs,
    kWhere,
    kLink,
    kVisited,
    kHover,
    kActive,
    kFocus,
    kEnabled,
    kDisabled,
    kChecked,
    kPseudoElement,  // ::before / ::after / ... — never matches a real element
    kUnknown,        // valid syntax but unsupported -> never matches
};

struct ComplexSelector;

struct PseudoClassSelector {
    PseudoKind kind = PseudoKind::kUnknown;
    AnPlusB nth{};
    std::vector<ComplexSelector> sub_selectors;  // :not() / :is() / :where()
    bool operator==(const PseudoClassSelector&) const = default;
};

using SimpleSelector =
    std::variant<TypeSelector, IdSelector, ClassSelector, AttributeSelector, PseudoClassSelector>;

struct CompoundSelector {
    std::vector<SimpleSelector> parts;
    Specificity specificity{};
    bool operator==(const CompoundSelector&) const = default;
};

enum class Combinator {
    kDescendant,         // whitespace
    kChild,              // >
    kNextSibling,        // +
    kSubsequentSibling,  // ~
};

struct ComplexSelector {
    // Stored left-to-right as written; compounds.back() is the subject (key)
    // selector matched against the candidate element first (right-to-left matching).
    std::vector<CompoundSelector> compounds;
    std::vector<Combinator> combinators;  // invariant: size == compounds.size() - 1
    Specificity specificity{};
    bool operator==(const ComplexSelector&) const = default;

    std::string to_string() const;
};

}  // namespace toy::css

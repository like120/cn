#include "toy/css/selector.hpp"

#include <charconv>
#include <sstream>

#include "toy/util/string.hpp"

namespace toy::css {

std::string Specificity::to_string() const {
    std::ostringstream os;
    os << "(" << a << "," << b << "," << c << ")";
    return os.str();
}

bool AnPlusB::matches(int index_1based) const {
    if (index_1based <= 0) return false;
    if (a == 0) return index_1based == b;
    const int64_t diff = static_cast<int64_t>(index_1based) - b;
    if ((diff > 0 && a < 0) || (diff < 0 && a > 0)) return false;
    return diff % a == 0;
}

std::optional<AnPlusB> parse_an_plus_b(std::string_view expr) {
    std::string s;
    s.reserve(expr.size());
    for (char c : expr) {
        if (!util::is_ascii_whitespace(c)) s.push_back(util::ascii_lower(c));
    }
    if (s.empty()) return std::nullopt;
    if (s == "odd") return AnPlusB{2, 1};
    if (s == "even") return AnPlusB{2, 0};

    auto parse_int = [](std::string_view v, int& out) -> bool {
        if (v.empty()) return false;
        // std::from_chars for int accepts leading '-' but not leading '+'.
        bool positive_sign = v.front() == '+';
        if (positive_sign) v.remove_prefix(1);
        if (v.empty()) return false;
        const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), out);
        return ec == std::errc{} && ptr == v.data() + v.size();
    };

    const size_t n_pos = s.find('n');
    if (n_pos == std::string::npos) {
        int b = 0;
        if (!parse_int(s, b)) return std::nullopt;
        return AnPlusB{0, b};
    }

    const std::string_view left(s.data(), n_pos);
    const std::string_view right(s.data() + n_pos + 1, s.size() - n_pos - 1);
    int a = 1;
    if (left.empty() || left == "+") {
        a = 1;
    } else if (left == "-") {
        a = -1;
    } else if (!parse_int(left, a)) {
        return std::nullopt;
    }

    int b = 0;
    if (!right.empty()) {
        if (right.front() != '+' && right.front() != '-') return std::nullopt;
        if (!parse_int(right, b)) return std::nullopt;
    }
    return AnPlusB{a, b};
}

std::string ComplexSelector::to_string() const {
    std::string out;
    for (size_t i = 0; i < compounds.size(); ++i) {
        if (i > 0) {
            switch (combinators[i - 1]) {
                case Combinator::kDescendant: out += " "; break;
                case Combinator::kChild: out += " > "; break;
                case Combinator::kNextSibling: out += " + "; break;
                case Combinator::kSubsequentSibling: out += " ~ "; break;
            }
        }
        for (const auto& part : compounds[i].parts) {
            if (const auto* t = std::get_if<TypeSelector>(&part)) {
                out += t->tag;
            } else if (const auto* id = std::get_if<IdSelector>(&part)) {
                out += "#" + id->id;
            } else if (const auto* cl = std::get_if<ClassSelector>(&part)) {
                out += "." + cl->name;
            } else if (const auto* at = std::get_if<AttributeSelector>(&part)) {
                out += "[" + at->name;
                switch (at->op) {
                    case AttrOp::kExists: break;
                    case AttrOp::kEquals: out += "=\"" + at->value + "\""; break;
                    case AttrOp::kIncludes: out += "~=\"" + at->value + "\""; break;
                    case AttrOp::kDashMatch: out += "|=\"" + at->value + "\""; break;
                    case AttrOp::kPrefix: out += "^=\"" + at->value + "\""; break;
                    case AttrOp::kSuffix: out += "$=\"" + at->value + "\""; break;
                    case AttrOp::kSubstring: out += "*=\"" + at->value + "\""; break;
                }
                out += "]";
            } else if (const auto* ps = std::get_if<PseudoClassSelector>(&part)) {
                switch (ps->kind) {
                    case PseudoKind::kFirstChild: out += ":first-child"; break;
                    case PseudoKind::kLastChild: out += ":last-child"; break;
                    case PseudoKind::kOnlyChild: out += ":only-child"; break;
                    case PseudoKind::kFirstOfType: out += ":first-of-type"; break;
                    case PseudoKind::kLastOfType: out += ":last-of-type"; break;
                    case PseudoKind::kOnlyOfType: out += ":only-of-type"; break;
                    case PseudoKind::kNthChild: out += ":nth-child(...)"; break;
                    case PseudoKind::kNthLastChild: out += ":nth-last-child(...)"; break;
                    case PseudoKind::kNthOfType: out += ":nth-of-type(...)"; break;
                    case PseudoKind::kRoot: out += ":root"; break;
                    case PseudoKind::kEmpty: out += ":empty"; break;
                    case PseudoKind::kNot: out += ":not(...)"; break;
                    case PseudoKind::kIs: out += ":is(...)"; break;
                    case PseudoKind::kWhere: out += ":where(...)"; break;
                    case PseudoKind::kLink: out += ":link"; break;
                    case PseudoKind::kVisited: out += ":visited"; break;
                    case PseudoKind::kHover: out += ":hover"; break;
                    case PseudoKind::kActive: out += ":active"; break;
                    case PseudoKind::kFocus: out += ":focus"; break;
                    case PseudoKind::kEnabled: out += ":enabled"; break;
                    case PseudoKind::kDisabled: out += ":disabled"; break;
                    case PseudoKind::kChecked: out += ":checked"; break;
                    case PseudoKind::kPseudoElement: out += "::pseudo-element"; break;
                    case PseudoKind::kUnknown: out += ":unknown"; break;
                }
            }
        }
    }
    return out;
}

}  // namespace toy::css

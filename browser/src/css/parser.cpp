#include "toy/css/parser.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <sstream>
#include <utility>

#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::css {

namespace {

constexpr size_t kMaxSelectorDepth = 64;

bool is_delim(const CssToken& t, char c) {
    return t.kind == CssTokenKind::kDelim && t.value.size() == 1 && t.value[0] == c;
}

// CSS Values 3 §5.1.1 absolute lengths -> CSS px (96dpi).
double absolute_length_to_px(double v, LengthUnit u) {
    switch (u) {
        case LengthUnit::kPx: return v;
        case LengthUnit::kPt: return v * (96.0 / 72.0);
        case LengthUnit::kPc: return v * 16.0;
        case LengthUnit::kCm: return v * (96.0 / 2.54);
        case LengthUnit::kMm: return v * (96.0 / 25.4);
        case LengthUnit::kIn: return v * 96.0;
        default: return v;
    }
}

bool is_length_like(const CssValue& v) {
    if (toy::css::holds_alternative<Length>(v) || toy::css::holds_alternative<Percentage>(v)) return true;
    if (const auto* n = toy::css::get_if<Number>(&v)) return n->value == 0.0;
    return false;
}

std::vector<CssValue> unwrap_space_list(const CssValue& v) {
    if (const auto* list = toy::css::get_if<ListValue>(&v)) {
        if (!list->comma_separated) return list->items;
    }
    return {v};
}

std::string join_raw_tokens(const std::vector<CssToken>& tokens) {
    std::string out;
    for (const auto& t : tokens) {
        switch (t.kind) {
            case CssTokenKind::kWhitespace: out.push_back(' '); break;
            case CssTokenKind::kComma: out.push_back(','); break;
            case CssTokenKind::kColon: out.push_back(':'); break;
            case CssTokenKind::kSemicolon: out.push_back(';'); break;
            case CssTokenKind::kLeftParen: out.push_back('('); break;
            case CssTokenKind::kRightParen: out.push_back(')'); break;
            case CssTokenKind::kFunction: out += t.value + "("; break;
            case CssTokenKind::kDimension:
            case CssTokenKind::kNumber:
            case CssTokenKind::kPercentage: {
                if (!out.empty() && out.back() != ' ' && out.back() != '(') out.push_back(' ');
                std::ostringstream os;
                os << t.number;
                out += os.str();
                if (t.kind == CssTokenKind::kDimension) out += t.value;
                if (t.kind == CssTokenKind::kPercentage) out.push_back('%');
                break;
            }
            case CssTokenKind::kString: out += "\"" + t.value + "\""; break;
            case CssTokenKind::kHash: out += "#" + t.value; break;
            case CssTokenKind::kAtKeyword: out += "@" + t.value; break;
            case CssTokenKind::kIdent:
                if (!out.empty() && (util::is_ascii_alnum(out.back()) || out.back() == '_' ||
                                     out.back() == '-' || out.back() == '#')) {
                    if (out.back() != '#') out.push_back(' ');
                }
                out += t.value;
                break;
            default: out += t.value; break;
        }
    }
    return out;
}

// Evaluates constant rgb()/rgba()/hsl()/hsla() component args (CSS Color 4).
std::optional<Color> eval_color_function(std::string_view name, const std::vector<CssToken>& args) {
    std::vector<CssToken> filtered;
    for (const auto& t : args) {
        if (t.kind == CssTokenKind::kWhitespace || t.kind == CssTokenKind::kComma ||
            is_delim(t, '/')) {
            continue;
        }
        filtered.push_back(t);
    }
    const bool hsl = name == "hsl" || name == "hsla";
    if (filtered.size() != 3 && filtered.size() != 4) return std::nullopt;

    auto number_of = [](const CssToken& t) -> std::optional<double> {
        if (t.kind == CssTokenKind::kNumber) return t.number;
        if (t.kind == CssTokenKind::kPercentage) return t.number;
        return std::nullopt;
    };
    auto alpha_of = [](const CssToken& t) -> std::optional<double> {
        if (t.kind == CssTokenKind::kNumber) return t.number;
        if (t.kind == CssTokenKind::kPercentage) return t.number / 100.0;
        return std::nullopt;
    };

    double a = 1.0;
    if (filtered.size() == 4) {
        const auto alpha = alpha_of(filtered[3]);
        if (!alpha) return std::nullopt;
        a = *alpha;
    }
    if (hsl) {
        double h = 0.0;
        if (filtered[0].kind == CssTokenKind::kNumber) {
            h = filtered[0].number;
        } else if (filtered[0].kind == CssTokenKind::kDimension && filtered[0].value == "deg") {
            h = filtered[0].number;
        } else {
            return std::nullopt;
        }
        if (filtered[1].kind != CssTokenKind::kPercentage ||
            filtered[2].kind != CssTokenKind::kPercentage) {
            return std::nullopt;
        }
        return hsl_to_rgb(h, filtered[1].number / 100.0, filtered[2].number / 100.0, a);
    }
    auto channel_of = [](const CssToken& t) -> std::optional<double> {
        if (t.kind == CssTokenKind::kNumber) return t.number;
        if (t.kind == CssTokenKind::kPercentage) return t.number * 255.0 / 100.0;
        return std::nullopt;
    };
    const auto r = channel_of(filtered[0]);
    const auto g = channel_of(filtered[1]);
    const auto b = channel_of(filtered[2]);
    if (!r || !g || !b) return std::nullopt;
    (void)number_of;
    auto clamp8 = [](double x) -> uint8_t {
        return static_cast<uint8_t>(std::lround(std::clamp(x, 0.0, 255.0)));
    };
    return Color{clamp8(*r), clamp8(*g), clamp8(*b),
                 static_cast<uint8_t>(std::lround(std::clamp(a, 0.0, 1.0) * 255.0))};
}

// Folds constant calc() expressions with compatible units (+, -, *, /).
// Returns nullopt when units are incompatible at computed-value time (e.g. % + px).
// `hard_error` is set ONLY for genuine syntax/math errors (div-by-zero, px*px,
// unbalanced parens, missing operand). Relative units (em/rem/v*), var(), and
// mixed-unit +/- return nullopt with hard_error == false so the expression
// survives as an unresolved calc() for computed/used-value time.
std::optional<CssValue> fold_constant_calc(const std::vector<CssToken>& args,
                                           bool& hard_error) {
    hard_error = false;
    struct Val {
        double num = 0.0;
        int unit_kind = 0;  // 0 = number, 1 = px-compatible length, 2 = percentage
    };
    struct Folder {
        std::vector<CssToken> toks;
        size_t i = 0;
        bool soft = false;   // valid but not constant at parse time
        bool hard = false;

        bool peek_op(char c) const {
            return i < toks.size() && toks[i].kind == CssTokenKind::kDelim &&
                   toks[i].value.size() == 1 && toks[i].value[0] == c;
        }

        Val primary() {
            if (soft || hard) return {};
            if (i >= toks.size()) { hard = true; return {}; }
            const auto& t = toks[i];
            if (t.kind == CssTokenKind::kLeftParen) {
                ++i;
                Val v = sum();
                if (hard || soft) return {};
                if (i >= toks.size() || toks[i].kind != CssTokenKind::kRightParen) {
                    hard = true;
                    return {};
                }
                ++i;
                return v;
            }
            if (t.kind == CssTokenKind::kNumber) {
                ++i;
                return {t.number, 0};
            }
            if (t.kind == CssTokenKind::kPercentage) {
                ++i;
                return {t.number, 2};
            }
            if (t.kind == CssTokenKind::kDimension) {
                ++i;
                const auto u = parse_length_unit(t.value);
                if (!u || *u == LengthUnit::kEm || *u == LengthUnit::kRem ||
                    *u == LengthUnit::kVw || *u == LengthUnit::kVh ||
                    *u == LengthUnit::kVmin || *u == LengthUnit::kVmax) {
                    soft = true;
                    return {};
                }
                return {absolute_length_to_px(t.number, *u), 1};
            }
            if (t.kind == CssTokenKind::kFunction) {
                // var() / min() / max() / clamp() inside calc(): resolve later.
                soft = true;
                return {};
            }
            hard = true;
            return {};
        }

        Val product() {
            Val a = primary();
            while (!soft && !hard && (peek_op('*') || peek_op('/'))) {
                const char op = toks[i++].value[0];
                const Val b = primary();
                if (soft || hard) return {};
                if (op == '/') {
                    if (b.unit_kind != 0 || b.num == 0.0) { hard = true; return {}; }
                    a.num /= b.num;
                } else if (b.unit_kind == 0) {
                    a.num *= b.num;
                } else if (a.unit_kind == 0) {
                    a = {a.num * b.num, b.unit_kind};
                } else {
                    hard = true;
                    return {};
                }
            }
            return a;
        }

        Val sum() {
            Val a = product();
            while (!soft && !hard && (peek_op('+') || peek_op('-'))) {
                const char op = toks[i++].value[0];
                const Val b = product();
                if (soft || hard) return {};
                if (a.unit_kind != b.unit_kind) { soft = true; return {}; }
                a.num = (op == '+') ? (a.num + b.num) : (a.num - b.num);
            }
            return a;
        }
    } f;

    for (const auto& t : args) {
        if (t.kind != CssTokenKind::kWhitespace) f.toks.push_back(t);
    }
    if (f.toks.empty()) { hard_error = true; return std::nullopt; }
    const Val v = f.sum();
    if (f.hard || (!f.soft && f.i != f.toks.size())) hard_error = true;
    if (f.soft || hard_error || !std::isfinite(v.num)) return std::nullopt;
    if (v.unit_kind == 0) return Number{v.num};
    if (v.unit_kind == 2) return Percentage{v.num};
    return Length{v.num, LengthUnit::kPx};
}

std::optional<CssValue> convert_single_token(const CssToken& t, size_t& idx,
                                             const std::vector<CssToken>& tokens, size_t depth);

std::vector<CssToken> collect_balanced_parens(size_t& idx, const std::vector<CssToken>& tokens) {
    // tokens[idx] is kFunction (its '(' already consumed by tokenizer) or kLeftParen.
    ++idx;
    int depth = 1;
    std::vector<CssToken> inner;
    while (idx < tokens.size()) {
        const auto& t = tokens[idx];
        if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++depth;
        if (t.kind == CssTokenKind::kRightParen) {
            --depth;
            if (depth == 0) {
                ++idx;
                return inner;
            }
        }
        inner.push_back(t);
        ++idx;
    }
    return inner;  // unclosed function at EOF: per css-syntax closed implicitly at EOF
}

std::optional<CssValue> convert_single_token(const CssToken& t, size_t& idx,
                                             const std::vector<CssToken>& tokens, size_t depth) {
    if (depth > kMaxSelectorDepth) return std::nullopt;
    switch (t.kind) {
        case CssTokenKind::kIdent:
            ++idx;
            return Keyword{t.value};  // standard idents lowercased by parser before here? see below
        case CssTokenKind::kHash: {
            ++idx;
            if (auto c = parse_hex_color(t.value)) return *c;
            return Keyword{"#" + t.value};
        }
        case CssTokenKind::kNumber:
            ++idx;
            return Number{t.number};
        case CssTokenKind::kPercentage:
            ++idx;
            return Percentage{t.number};
        case CssTokenKind::kDimension: {
            ++idx;
            const auto unit = parse_length_unit(t.value);
            if (!unit) {
                // Non-length dimensions (deg, s, ...) are preserved as functions so
                // property validators reject them unless explicitly handled.
                FunctionValue fv;
                fv.name = "__dimension__";
                fv.raw_text = t.value;
                fv.args.push_back(Number{t.number});
                return fv;
            }
            return Length{t.number, *unit};
        }
        case CssTokenKind::kString:
            ++idx;
            return StringValue{t.value};
        case CssTokenKind::kUrl: {
            ++idx;
            FunctionValue fv;
            fv.name = "url";
            fv.raw_text = t.value;
            return fv;
        }
        case CssTokenKind::kFunction: {
            const std::string fname = util::to_ascii_lower(t.value);
            const std::vector<CssToken> inner = collect_balanced_parens(idx, tokens);
            if (fname == "rgb" || fname == "rgba" || fname == "hsl" || fname == "hsla") {
                return eval_color_function(fname, inner);
            }
            if (fname == "calc") {
                bool hard_error = false;
                if (auto folded = fold_constant_calc(inner, hard_error)) return *folded;
                if (hard_error || inner.empty()) return std::nullopt;
            }
            FunctionValue fv;
            fv.name = fname;
            fv.raw_text = util::trim_ascii_whitespace(join_raw_tokens(inner));
            return fv;
        }
        case CssTokenKind::kDelim:
            if (is_delim(t, '/')) {
                ++idx;
                return Keyword{"/"};
            }
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

// CSS Syntax Level 3 §5 "The An+B microsyntax": parses directly from tokens
// because tokenization splits 2n+1 into Dimension(2,"n") + Number(+1), and
// n-1 into a single Ident("n-1").
std::optional<AnPlusB> parse_nth_tokens(const std::vector<CssToken>& raw) {
    std::vector<CssToken> toks;
    for (const auto& t : raw) {
        if (t.kind != CssTokenKind::kWhitespace) toks.push_back(t);
    }
    if (toks.empty()) return std::nullopt;
    auto as_int = [](const CssToken& t, int& out) -> bool {
        if (t.kind != CssTokenKind::kNumber || t.number_type != NumberType::kInteger) return false;
        out = static_cast<int>(t.number);
        return static_cast<double>(out) == t.number;
    };

    if (toks.size() == 1) {
        const auto& t = toks[0];
        if (t.kind == CssTokenKind::kIdent) {
            const std::string s = util::to_ascii_lower(t.value);
            if (s == "odd") return AnPlusB{2, 1};
            if (s == "even") return AnPlusB{2, 0};
            if (s == "n") return AnPlusB{1, 0};
            if (s == "-n") return AnPlusB{-1, 0};
            // Forms like "n-3" or "-n-2" (single ident token)
            const size_t npos = s.find('n');
            if (npos != std::string::npos) {
                std::string rebuilt = s;
                if (npos + 1 < s.size() && s[npos + 1] != '+' && s[npos + 1] != '-') {
                    return std::nullopt;
                }
                return parse_an_plus_b(rebuilt);
            }
            return std::nullopt;
        }
        if (t.kind == CssTokenKind::kNumber) {
            int b = 0;
            if (!as_int(t, b)) return std::nullopt;
            return AnPlusB{0, b};
        }
        if (t.kind == CssTokenKind::kDimension && t.number_type == NumberType::kInteger) {
            const std::string unit = util::to_ascii_lower(t.value);
            const int a = static_cast<int>(t.number);
            if (unit == "n") return AnPlusB{a, 0};
            if (unit.size() >= 2 && unit[0] == 'n' && (unit[1] == '-' || unit[1] == '+')) {
                int b = 0;
                const std::string tail = unit.substr(1);
                const auto [ptr, ec] =
                    std::from_chars(tail.data(), tail.data() + tail.size(), b);
                if (ec == std::errc{} && ptr == tail.data() + tail.size()) return AnPlusB{a, b};
            }
        }
        return std::nullopt;
    }

    // Multi-token forms: [n | -n | An | n- | An-] followed by signed B or ['+' B].
    int a = 0;
    bool expect_negative_b = false;
    const auto& head = toks[0];
    if (head.kind == CssTokenKind::kIdent) {
        const std::string s = util::to_ascii_lower(head.value);
        if (s == "n") a = 1;
        else if (s == "-n") a = -1;
        else if (s == "n-") { a = 1; expect_negative_b = true; }
        else if (s == "-n-") { a = -1; expect_negative_b = true; }
        else return std::nullopt;
    } else if (head.kind == CssTokenKind::kDimension &&
               head.number_type == NumberType::kInteger) {
        const std::string unit = util::to_ascii_lower(head.value);
        a = static_cast<int>(head.number);
        if (unit == "n") expect_negative_b = false;
        else if (unit == "n-") expect_negative_b = true;
        else return std::nullopt;
    } else {
        return std::nullopt;
    }

    if (toks.size() == 2) {
        int b = 0;
        if (!as_int(toks[1], b)) return std::nullopt;
        if (expect_negative_b) {
            if (b < 0) return std::nullopt;
            b = -b;
        }
        return AnPlusB{a, b};
    }
    if (toks.size() == 3 && is_delim(toks[1], '+') && !expect_negative_b) {
        int b = 0;
        if (!as_int(toks[2], b) || b < 0) return std::nullopt;
        return AnPlusB{a, b};
    }
    return std::nullopt;
}

bool starts_compound(const CssToken& t) {
    if (t.kind == CssTokenKind::kIdent || t.kind == CssTokenKind::kHash ||
        t.kind == CssTokenKind::kLeftBracket || t.kind == CssTokenKind::kColon) {
        return true;
    }
    return is_delim(t, '*') || is_delim(t, '.');
}

Specificity simple_specificity(const SimpleSelector& s) {
    if (std::holds_alternative<IdSelector>(s)) return Specificity{1, 0, 0};
    if (const auto* t = std::get_if<TypeSelector>(&s)) {
        return t->tag == "*" ? Specificity{0, 0, 0} : Specificity{0, 0, 1};
    }
    if (const auto* ps = std::get_if<PseudoClassSelector>(&s)) {
        if (ps->kind == PseudoKind::kWhere) return Specificity{0, 0, 0};
        if (ps->kind == PseudoKind::kPseudoElement) return Specificity{0, 0, 1};
        // Selectors Level 4 §17: specificity of :is() / :not() is REPLACED by the
        // most specific complex selector in its argument list (not added to b).
        if (ps->kind == PseudoKind::kNot || ps->kind == PseudoKind::kIs) {
            Specificity max_sub{};
            for (const auto& sub : ps->sub_selectors) {
                if (sub.specificity > max_sub) max_sub = sub.specificity;
            }
            return max_sub;
        }
        return Specificity{0, 1, 0};
    }
    return Specificity{0, 1, 0};  // class / attribute
}

}  // namespace

bool MediaQuery::matches(double viewport_width, double viewport_height) const {
    bool result = (media_type == "all" || media_type == "screen");
    for (const auto& c : conditions) {
        if (c.feature == "min-width") result = result && (viewport_width >= c.value_px);
        else if (c.feature == "max-width") result = result && (viewport_width <= c.value_px);
        else if (c.feature == "width") result = result && (std::abs(viewport_width - c.value_px) < 0.01);
        else if (c.feature == "min-height") result = result && (viewport_height >= c.value_px);
        else if (c.feature == "max-height") result = result && (viewport_height <= c.value_px);
        else if (c.feature == "height") result = result && (std::abs(viewport_height - c.value_px) < 0.01);
        else result = false;  // unsupported feature -> false per Media Queries spec
    }
    return negated ? !result : result;
}

std::string MediaQuery::to_string() const {
    std::ostringstream os;
    if (negated) os << "not ";
    os << media_type;
    for (const auto& c : conditions) {
        os << " and (" << c.feature << ": " << c.value_px << "px)";
    }
    return os.str();
}

namespace {

void collect_rules_recursive(const std::vector<RuleWrapper>& rules, size_t sheet_index,
                             double vw, double vh, uint64_t& counter,
                             std::vector<MatchedRuleRef>& out) {
    for (const auto& wrapper : rules) {
        if (const auto* style = std::get_if<StyleRule>(&wrapper.data)) {
            out.push_back(MatchedRuleRef{style, (static_cast<uint64_t>(sheet_index) << 32) | counter});
        } else if (const auto* media = std::get_if<MediaRule>(&wrapper.data)) {
            if (media->query.matches(vw, vh)) {
                collect_rules_recursive(media->rules, sheet_index, vw, vh, counter, out);
            }
        }
        ++counter;
    }
}

}  // namespace

std::vector<MatchedRuleRef> collect_active_rules(const Stylesheet& sheet, size_t sheet_index,
                                                 double viewport_width, double viewport_height) {
    std::vector<MatchedRuleRef> out;
    uint64_t counter = 0;
    collect_rules_recursive(sheet.rules, sheet_index, viewport_width, viewport_height, counter, out);
    return out;
}

std::optional<MediaQuery> CssParser::parse_single_media_query() {
    auto q = parse_media_query_list();
    if (!q) return std::nullopt;
    skip_ws();
    if (tz_.peek().kind != CssTokenKind::kEof) return std::nullopt;
    return q;
}

std::optional<MediaQuery> parse_media_query(std::string_view text) {
    return CssParser(text).parse_single_media_query();
}

std::optional<CssValue> tokens_to_value(const std::vector<CssToken>& tokens) {
    if (tokens.empty()) return std::nullopt;
    // Split top-level comma groups.
    std::vector<std::vector<CssToken>> groups(1);
    int paren = 0;
    for (const auto& t : tokens) {
        if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++paren;
        if (t.kind == CssTokenKind::kRightParen) --paren;
        if (paren < 0) return std::nullopt;
        if (t.kind == CssTokenKind::kComma && paren == 0) {
            if (groups.back().empty()) return std::nullopt;  // leading/double comma
            groups.emplace_back();
        } else if (t.kind != CssTokenKind::kWhitespace) {
            groups.back().push_back(t);
        }
    }
    if (paren != 0 || groups.back().empty()) return std::nullopt;

    std::vector<CssValue> group_values;
    for (const auto& g : groups) {
        std::vector<CssValue> items;
        size_t i = 0;
        while (i < g.size()) {
            auto v = convert_single_token(g[i], i, g, 0);
            if (!v) return std::nullopt;
            items.push_back(std::move(*v));
        }
        if (items.empty()) return std::nullopt;
        if (items.size() == 1) {
            group_values.push_back(std::move(items.front()));
        } else {
            group_values.push_back(ListValue{std::move(items), false});
        }
    }
    if (group_values.size() == 1) return std::move(group_values.front());
    return ListValue{std::move(group_values), true};
}

CssParser::CssParser(std::string_view source) : tz_(source) {}

void CssParser::skip_ws() {
    while (tz_.peek().kind == CssTokenKind::kWhitespace) (void)tz_.next();
}

CssToken CssParser::next_non_ws() {
    skip_ws();
    return tz_.next();
}

Stylesheet CssParser::parse_stylesheet(std::string source_url) {
    Stylesheet sheet;
    sheet.source_url = std::move(source_url);
    sheet.rules = parse_rule_list();
    sheet.parse_errors = errors_;
    return sheet;
}

std::vector<RuleWrapper> CssParser::parse_rule_list() {
    std::vector<RuleWrapper> rules;
    if (depth_ > kMaxSelectorDepth) return rules;
    for (;;) {
        skip_ws();
        CssToken tok = tz_.peek();
        if (tok.kind == CssTokenKind::kEof || tok.kind == CssTokenKind::kRightBrace) break;
        if (tok.kind == CssTokenKind::kCdo || tok.kind == CssTokenKind::kCdc) {
            (void)tz_.next();
            continue;
        }
        if (tok.kind == CssTokenKind::kAtKeyword) {
            (void)tz_.next();
            const std::string at_name = util::to_ascii_lower(tok.value);
            if (at_name == "media") {
                auto query = parse_media_query_list();
                if (!consume_block_open()) {
                    ++errors_;
                    break;
                }
                MediaRule mr;
                mr.order = next_order_++;
                if (query) {
                    mr.query = std::move(*query);
                } else {
                    ++errors_;
                    mr.query.media_type = "__invalid__";  // never matches (not negated)
                }
                ++depth_;
                mr.rules = parse_rule_list();
                --depth_;
                skip_balanced_block();
                rules.emplace_back(std::move(mr));
                continue;
            }
            if (at_name == "import") {
                skip_ws();
                CssToken target = tz_.next();
                ImportRule ir;
                ir.order = next_order_++;
                if (target.kind == CssTokenKind::kString || target.kind == CssTokenKind::kUrl) {
                    ir.url = target.value;
                    skip_ws();
                    if (tz_.peek().kind != CssTokenKind::kSemicolon &&
                        tz_.peek().kind != CssTokenKind::kEof) {
                        ir.media = parse_media_query_list();
                    }
                    // Consume trailing ';' if present.
                    while (tz_.peek().kind != CssTokenKind::kSemicolon &&
                           tz_.peek().kind != CssTokenKind::kEof) {
                        (void)tz_.next();
                    }
                    if (tz_.peek().kind == CssTokenKind::kSemicolon) (void)tz_.next();
                    rules.emplace_back(std::move(ir));
                } else {
                    ++errors_;
                    while (tz_.peek().kind != CssTokenKind::kSemicolon &&
                           tz_.peek().kind != CssTokenKind::kEof) {
                        if (tz_.peek().kind == CssTokenKind::kLeftBrace) {
                            (void)tz_.next();
                            skip_balanced_block();
                            break;
                        }
                        (void)tz_.next();
                    }
                    if (tz_.peek().kind == CssTokenKind::kSemicolon) (void)tz_.next();
                }
                continue;
            }
            if (at_name == "charset") {
                while (tz_.peek().kind != CssTokenKind::kSemicolon &&
                       tz_.peek().kind != CssTokenKind::kEof) {
                    (void)tz_.next();
                }
                if (tz_.peek().kind == CssTokenKind::kSemicolon) (void)tz_.next();
                continue;
            }
            // Unknown at-rule: skip prelude and optional balanced block.
            while (tz_.peek().kind != CssTokenKind::kSemicolon &&
                   tz_.peek().kind != CssTokenKind::kLeftBrace &&
                   tz_.peek().kind != CssTokenKind::kEof) {
                (void)tz_.next();
            }
            if (tz_.peek().kind == CssTokenKind::kSemicolon) (void)tz_.next();
            else if (tz_.peek().kind == CssTokenKind::kLeftBrace) {
                (void)tz_.next();
                skip_balanced_block();
            }
            continue;
        }

        // Qualified style rule: selector prelude followed by '{' declarations '}'.
        auto selectors = parse_selector_list_until(/*stop_at_paren=*/false, /*forgiving=*/false);
        if (!consume_block_open()) {
            ++errors_;
            break;
        }
        ++depth_;
        auto declarations = parse_declaration_list();
        --depth_;
        skip_balanced_block();
        if (selectors && !selectors->empty()) {
            StyleRule sr;
            sr.order = next_order_++;
            sr.selectors = std::move(*selectors);
            sr.declarations = std::move(declarations);
            rules.emplace_back(std::move(sr));
        } else {
            ++errors_;  // invalid selector list: entire rule dropped (CSS2.1 §4.1.7)
        }
    }
    return rules;
}

bool CssParser::consume_block_open() {
    skip_ws();
    if (tz_.peek().kind == CssTokenKind::kLeftBrace) {
        (void)tz_.next();
        return true;
    }
    // Recover from malformed prelude by scanning to next '{' or EOF.
    while (tz_.peek().kind != CssTokenKind::kLeftBrace &&
           tz_.peek().kind != CssTokenKind::kEof) {
        (void)tz_.next();
    }
    if (tz_.peek().kind == CssTokenKind::kLeftBrace) {
        (void)tz_.next();
        return true;
    }
    return false;
}

void CssParser::skip_balanced_block() {
    skip_ws();
    if (tz_.peek().kind == CssTokenKind::kRightBrace) {
        (void)tz_.next();
        return;
    }
    // Scan to matching close (we are one level inside '{').
    int depth = 1;
    while (depth > 0) {
        const CssToken t = tz_.next();
        if (t.kind == CssTokenKind::kEof) break;
        if (t.kind == CssTokenKind::kLeftBrace) ++depth;
        else if (t.kind == CssTokenKind::kRightBrace) --depth;
    }
}

std::vector<Declaration> CssParser::parse_declaration_list() {
    std::vector<Declaration> out;
    for (;;) {
        skip_ws();
        const CssTokenKind k = tz_.peek().kind;
        if (k == CssTokenKind::kEof || k == CssTokenKind::kRightBrace) break;
        if (k == CssTokenKind::kSemicolon) {
            (void)tz_.next();
            continue;
        }
        if (k == CssTokenKind::kAtKeyword) {
            // Nested at-rules inside style blocks not supported; skip safely.
            (void)tz_.next();
            while (tz_.peek().kind != CssTokenKind::kSemicolon &&
                   tz_.peek().kind != CssTokenKind::kLeftBrace &&
                   tz_.peek().kind != CssTokenKind::kEof) {
                (void)tz_.next();
            }
            if (tz_.peek().kind == CssTokenKind::kSemicolon) (void)tz_.next();
            else if (tz_.peek().kind == CssTokenKind::kLeftBrace) {
                (void)tz_.next();
                skip_balanced_block();
            }
            ++errors_;
            continue;
        }
        if (auto decls = parse_declarations_resilient()) {
            for (auto& d : *decls) out.push_back(std::move(d));
        }
    }
    return out;
}

std::optional<std::vector<ComplexSelector>> CssParser::parse_selector_list() {
    auto list = parse_selector_list_until(/*stop_at_paren=*/false, /*forgiving=*/false);
    skip_ws();
    if (tz_.peek().kind != CssTokenKind::kEof) return std::nullopt;
    return list;
}

std::optional<std::vector<ComplexSelector>> CssParser::parse_selector_list_until(
    bool stop_at_paren, bool forgiving) {
    std::vector<ComplexSelector> out;
    for (;;) {
        skip_ws();
        const CssTokenKind k = tz_.peek().kind;
        if (k == CssTokenKind::kEof || k == CssTokenKind::kLeftBrace ||
            (stop_at_paren && k == CssTokenKind::kRightParen)) {
            break;
        }
        // Forgiving lists (:is/:where) recover each failed sub-selector up to ',' or ')'.
        if (forgiving) {
            std::vector<CssToken> sub_tokens;
            int parens = 0;
            int brackets = 0;
            while (true) {
                const CssToken t = tz_.peek();
                if (t.kind == CssTokenKind::kEof) break;
                if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++parens;
                if (t.kind == CssTokenKind::kRightParen) {
                    if (parens == 0 && stop_at_paren) break;
                    --parens;
                }
                if (t.kind == CssTokenKind::kLeftBracket) ++brackets;
                if (t.kind == CssTokenKind::kRightBracket) --brackets;
                if (t.kind == CssTokenKind::kComma && parens == 0 && brackets == 0) break;
                if (t.kind == CssTokenKind::kLeftBrace && parens == 0) break;
                sub_tokens.push_back(tz_.next());
            }
            // Re-parse just this sub-selector with a fresh parser to isolate failures.
            const std::string sub_src = join_raw_tokens(sub_tokens);
            if (!sub_src.empty()) {
                CssParser sub_parser(sub_src);
                if (auto one = sub_parser.parse_complex_selector(stop_at_paren)) {
                    sub_parser.skip_ws();
                    if (sub_parser.tz_.peek().kind == CssTokenKind::kEof) {
                        out.push_back(std::move(*one));
                    }
                }
            }
        } else {
            auto sel = parse_complex_selector(stop_at_paren);
            if (!sel) return std::nullopt;
            out.push_back(std::move(*sel));
        }
        skip_ws();
        if (tz_.peek().kind == CssTokenKind::kComma) {
            (void)tz_.next();
            skip_ws();
            if (tz_.peek().kind == CssTokenKind::kLeftBrace ||
                tz_.peek().kind == CssTokenKind::kEof ||
                (stop_at_paren && tz_.peek().kind == CssTokenKind::kRightParen)) {
                if (!forgiving) return std::nullopt;  // trailing comma
                break;
            }
            continue;
        }
        break;
    }
    if (out.empty() && !forgiving) return std::nullopt;
    return out;
}

std::optional<ComplexSelector> CssParser::parse_complex_selector(bool stop_at_paren) {
    if (depth_ > kMaxSelectorDepth) return std::nullopt;
    ComplexSelector sel;
    skip_ws();
    auto first = parse_compound_selector();
    if (!first) return std::nullopt;
    sel.specificity += first->specificity;
    sel.compounds.push_back(std::move(*first));

    for (;;) {
        bool had_ws = false;
        while (tz_.peek().kind == CssTokenKind::kWhitespace) {
            (void)tz_.next();
            had_ws = true;
        }
        const CssToken look = tz_.peek();
        if (look.kind == CssTokenKind::kEof || look.kind == CssTokenKind::kComma ||
            look.kind == CssTokenKind::kLeftBrace ||
            (stop_at_paren && look.kind == CssTokenKind::kRightParen)) {
            break;
        }

        Combinator comb;
        if (is_delim(look, '>')) comb = Combinator::kChild;
        else if (is_delim(look, '+')) comb = Combinator::kNextSibling;
        else if (is_delim(look, '~')) comb = Combinator::kSubsequentSibling;
        else if (had_ws && starts_compound(look)) comb = Combinator::kDescendant;
        else return std::nullopt;  // unexpected token between compounds

        if (comb != Combinator::kDescendant) {
            (void)tz_.next();
            skip_ws();
        }
        if (!starts_compound(tz_.peek())) return std::nullopt;  // dangling combinator
        auto next_compound = parse_compound_selector();
        if (!next_compound) return std::nullopt;
        sel.specificity += next_compound->specificity;
        sel.combinators.push_back(comb);
        sel.compounds.push_back(std::move(*next_compound));
    }
    return sel;
}

std::optional<CompoundSelector> CssParser::parse_compound_selector() {
    ++depth_;
    struct Guard {
        size_t& d;
        ~Guard() { --d; }
    } guard{depth_};

    CompoundSelector compound;
    auto add_part = [&](SimpleSelector part) {
        compound.parts.push_back(std::move(part));
        compound.specificity += simple_specificity(compound.parts.back());
    };

    CssToken first = tz_.peek();
    if (first.kind == CssTokenKind::kIdent) {
        (void)tz_.next();
        add_part(TypeSelector{util::to_ascii_lower(first.value)});
    } else if (is_delim(first, '*')) {
        (void)tz_.next();
        add_part(TypeSelector{"*"});
    }

    for (;;) {
        const CssToken t = tz_.peek();
        if (t.kind == CssTokenKind::kHash) {
            if (!t.hash_is_id) return std::nullopt;  // e.g. #123 is not a valid ID selector
            (void)tz_.next();
            add_part(IdSelector{t.value});
        } else if (is_delim(t, '.')) {
            (void)tz_.next();
            const CssToken name = tz_.next();
            if (name.kind != CssTokenKind::kIdent) return std::nullopt;
            add_part(ClassSelector{name.value});  // class names are case-sensitive
        } else if (t.kind == CssTokenKind::kLeftBracket) {
            auto attr = parse_attribute_selector();
            if (!attr) return std::nullopt;
            add_part(std::move(*attr));
        } else if (t.kind == CssTokenKind::kColon) {
            auto pseudo = parse_pseudo_selector();
            if (!pseudo) return std::nullopt;
            add_part(std::move(*pseudo));
        } else {
            break;
        }
    }
    if (compound.parts.empty()) return std::nullopt;
    return compound;
}

std::optional<SimpleSelector> CssParser::parse_attribute_selector() {
    (void)tz_.next();  // '['
    skip_ws();
    const CssToken name = tz_.next();
    if (name.kind != CssTokenKind::kIdent) return std::nullopt;
    AttributeSelector attr;
    attr.name = util::to_ascii_lower(name.value);
    skip_ws();
    if (tz_.peek().kind == CssTokenKind::kRightBracket) {
        (void)tz_.next();
        attr.op = AttrOp::kExists;
        return attr;
    }

    CssToken op1 = tz_.next();
    if (is_delim(op1, '=')) {
        attr.op = AttrOp::kEquals;
    } else if (op1.kind == CssTokenKind::kDelim && op1.value.size() == 1) {
        const CssToken eq = tz_.next();
        if (!is_delim(eq, '=')) return std::nullopt;
        switch (op1.value[0]) {
            case '~': attr.op = AttrOp::kIncludes; break;
            case '|': attr.op = AttrOp::kDashMatch; break;
            case '^': attr.op = AttrOp::kPrefix; break;
            case '$': attr.op = AttrOp::kSuffix; break;
            case '*': attr.op = AttrOp::kSubstring; break;
            default: return std::nullopt;
        }
    } else {
        return std::nullopt;
    }

    skip_ws();
    const CssToken val = tz_.next();
    if (val.kind != CssTokenKind::kString && val.kind != CssTokenKind::kIdent) {
        return std::nullopt;
    }
    attr.value = val.value;
    skip_ws();
    if (tz_.peek().kind == CssTokenKind::kIdent) {
        const CssToken flag = tz_.next();
        if (util::ascii_iequals(flag.value, "i")) attr.case_insensitive = true;
        else if (!util::ascii_iequals(flag.value, "s")) return std::nullopt;
        skip_ws();
    }
    if (tz_.peek().kind != CssTokenKind::kRightBracket) return std::nullopt;
    (void)tz_.next();
    return attr;
}

std::optional<SimpleSelector> CssParser::parse_pseudo_selector() {
    (void)tz_.next();  // ':'
    PseudoClassSelector ps;
    if (tz_.peek().kind == CssTokenKind::kColon) {
        (void)tz_.next();  // '::' pseudo-element
        ps.kind = PseudoKind::kPseudoElement;
        const CssToken name = tz_.next();
        if (name.kind == CssTokenKind::kFunction) {
            int parens = 1;
            while (parens > 0) {
                const CssToken t = tz_.next();
                if (t.kind == CssTokenKind::kEof) break;
                if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++parens;
                if (t.kind == CssTokenKind::kRightParen) --parens;
            }
        } else if (name.kind != CssTokenKind::kIdent) {
            return std::nullopt;
        }
        return ps;
    }

    const CssToken name = tz_.next();
    const std::string lowered = util::to_ascii_lower(name.value);
    if (name.kind == CssTokenKind::kIdent) {
        if (lowered == "first-child") ps.kind = PseudoKind::kFirstChild;
        else if (lowered == "last-child") ps.kind = PseudoKind::kLastChild;
        else if (lowered == "only-child") ps.kind = PseudoKind::kOnlyChild;
        else if (lowered == "first-of-type") ps.kind = PseudoKind::kFirstOfType;
        else if (lowered == "last-of-type") ps.kind = PseudoKind::kLastOfType;
        else if (lowered == "only-of-type") ps.kind = PseudoKind::kOnlyOfType;
        else if (lowered == "root") ps.kind = PseudoKind::kRoot;
        else if (lowered == "empty") ps.kind = PseudoKind::kEmpty;
        else if (lowered == "link") ps.kind = PseudoKind::kLink;
        else if (lowered == "visited") ps.kind = PseudoKind::kVisited;
        else if (lowered == "hover") ps.kind = PseudoKind::kHover;
        else if (lowered == "active") ps.kind = PseudoKind::kActive;
        else if (lowered == "focus") ps.kind = PseudoKind::kFocus;
        else if (lowered == "enabled") ps.kind = PseudoKind::kEnabled;
        else if (lowered == "disabled") ps.kind = PseudoKind::kDisabled;
        else if (lowered == "checked") ps.kind = PseudoKind::kChecked;
        else if (lowered == "before" || lowered == "after" || lowered == "first-line" ||
                 lowered == "first-letter") {
            ps.kind = PseudoKind::kPseudoElement;  // legacy single-colon pseudo-elements
        } else {
            return std::nullopt;  // unknown non-functional pseudo-class invalidates selector
        }
        return ps;
    }
    if (name.kind != CssTokenKind::kFunction) return std::nullopt;

    if (lowered == "not" || lowered == "is" || lowered == "where") {
        const bool forgiving = (lowered == "is" || lowered == "where");
        ps.kind = lowered == "not" ? PseudoKind::kNot
                                   : (lowered == "is" ? PseudoKind::kIs : PseudoKind::kWhere);
        auto subs = parse_selector_list_until(/*stop_at_paren=*/true, forgiving);
        skip_ws();
        if (tz_.peek().kind == CssTokenKind::kRightParen) (void)tz_.next();
        if (!subs || subs->empty()) return std::nullopt;
        ps.sub_selectors = std::move(*subs);
        return ps;
    }

    if (lowered == "nth-child" || lowered == "nth-last-child" || lowered == "nth-of-type") {
        ps.kind = lowered == "nth-child" ? PseudoKind::kNthChild
                                         : (lowered == "nth-last-child"
                                                ? PseudoKind::kNthLastChild
                                                : PseudoKind::kNthOfType);
        std::vector<CssToken> inner;
        size_t idx = 0;
        // tz_ sits right after '(' of kFunction.
        int parens = 1;
        while (parens > 0) {
            const CssToken t = tz_.next();
            if (t.kind == CssTokenKind::kEof) break;
            if (t.kind == CssTokenKind::kRightParen) {
                --parens;
                if (parens == 0) break;
            }
            if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++parens;
            inner.push_back(t);
        }
        (void)idx;
        auto nth = parse_nth_tokens(inner);
        if (!nth) return std::nullopt;
        ps.nth = *nth;
        return ps;
    }

    return std::nullopt;  // unsupported functional pseudo-class
}

bool CssParser::parse_media_feature(MediaCondition& out) {
    if (tz_.peek().kind != CssTokenKind::kLeftParen) return false;
    (void)tz_.next();
    skip_ws();
    const CssToken name = tz_.next();
    if (name.kind != CssTokenKind::kIdent) return false;
    out.feature = util::to_ascii_lower(name.value);
    skip_ws();
    if (tz_.peek().kind != CssTokenKind::kColon) return false;
    (void)tz_.next();
    skip_ws();
    const CssToken val = tz_.next();
    if (val.kind == CssTokenKind::kNumber && val.number == 0.0) {
        out.value_px = 0.0;
    } else if (val.kind == CssTokenKind::kDimension) {
        const auto unit = parse_length_unit(val.value);
        if (!unit) return false;
        // Media Queries §5: em/rem in media queries use initial font-size (16px).
        if (*unit == LengthUnit::kEm || *unit == LengthUnit::kRem) out.value_px = val.number * 16.0;
        else out.value_px = absolute_length_to_px(val.number, *unit);
    } else {
        return false;
    }
    skip_ws();
    if (tz_.peek().kind != CssTokenKind::kRightParen) return false;
    (void)tz_.next();
    return true;
}

std::optional<MediaQuery> CssParser::parse_media_query_list() {
    skip_ws();
    // Only the first media query in a comma list is needed unless separated by ',';
    // for comma lists, if ANY matches we keep an "all" query when appropriate.
    MediaQuery q;
    CssToken t = tz_.peek();
    if (t.kind == CssTokenKind::kIdent) {
        const std::string word = util::to_ascii_lower(t.value);
        if (word == "not") {
            q.negated = true;
            (void)tz_.next();
            skip_ws();
            t = tz_.peek();
        } else if (word == "only") {
            (void)tz_.next();
            skip_ws();
            t = tz_.peek();
        }
        if (t.kind == CssTokenKind::kIdent) {
            q.media_type = util::to_ascii_lower(t.value);
            (void)tz_.next();
            if (q.media_type != "all" && q.media_type != "screen" && q.media_type != "print") {
                q.media_type = "print";  // unknown media type -> never matches on screen
            }
        }
    }
    skip_ws();
    while (tz_.peek().kind == CssTokenKind::kLeftParen ||
           (tz_.peek().kind == CssTokenKind::kIdent &&
            util::ascii_iequals(tz_.peek().value, "and"))) {
        if (tz_.peek().kind == CssTokenKind::kIdent) {
            (void)tz_.next();
            skip_ws();
        }
        MediaCondition cond;
        if (!parse_media_feature(cond)) return std::nullopt;
        q.conditions.push_back(std::move(cond));
        skip_ws();
    }
    if (tz_.peek().kind == CssTokenKind::kComma) {
        // Simplify multi-query lists: if this query matches all viewports can't be
        // decided at parse time; evaluate by marking media_type "screen" and clearing
        // conditions only if the first branch is unconditional. Otherwise keep first.
        while (tz_.peek().kind != CssTokenKind::kLeftBrace &&
               tz_.peek().kind != CssTokenKind::kSemicolon &&
               tz_.peek().kind != CssTokenKind::kEof) {
            (void)tz_.next();
        }
        if (q.media_type == "all" && q.conditions.empty() && !q.negated) return q;
    }
    return q;
}

std::vector<CssToken> CssParser::collect_declaration_tokens() {
    std::vector<CssToken> tokens;
    int parens = 0;
    int brackets = 0;
    int braces = 0;
    for (;;) {
        const CssToken t = tz_.peek();
        if (t.kind == CssTokenKind::kEof) break;
        if (parens == 0 && brackets == 0 && braces == 0) {
            if (t.kind == CssTokenKind::kSemicolon) {
                (void)tz_.next();
                break;
            }
            if (t.kind == CssTokenKind::kRightBrace) break;  // leave '}' for caller
        }
        (void)tz_.next();
        if (t.kind == CssTokenKind::kFunction || t.kind == CssTokenKind::kLeftParen) ++parens;
        else if (t.kind == CssTokenKind::kRightParen) --parens;
        else if (t.kind == CssTokenKind::kLeftBracket) ++brackets;
        else if (t.kind == CssTokenKind::kRightBracket) --brackets;
        else if (t.kind == CssTokenKind::kLeftBrace) ++braces;
        else if (t.kind == CssTokenKind::kRightBrace) --braces;
        if (parens < 0) parens = 0;
        if (brackets < 0) brackets = 0;
        tokens.push_back(t);
    }
    return tokens;
}

std::optional<std::vector<Declaration>> CssParser::parse_declarations_resilient() {
    std::vector<CssToken> tokens = collect_declaration_tokens();
    size_t i = 0;
    auto skip_ws_i = [&]() {
        while (i < tokens.size() && tokens[i].kind == CssTokenKind::kWhitespace) ++i;
    };
    skip_ws_i();
    if (i >= tokens.size() || tokens[i].kind != CssTokenKind::kIdent) {
        ++errors_;
        return std::nullopt;
    }
    std::string prop = tokens[i++].value;
    const bool is_custom = prop.size() > 2 && prop.substr(0, 2) == "--";
    if (!is_custom) prop = util::to_ascii_lower(prop);
    skip_ws_i();
    if (i >= tokens.size() || tokens[i].kind != CssTokenKind::kColon) {
        ++errors_;
        return std::nullopt;
    }
    ++i;
    std::vector<CssToken> val_tokens(tokens.begin() + static_cast<std::ptrdiff_t>(i), tokens.end());
    while (!val_tokens.empty() && val_tokens.back().kind == CssTokenKind::kWhitespace) {
        val_tokens.pop_back();
    }

    // Strip trailing !important (CSS2.1 §4.3 / Syntax §5.4.6).
    bool important = false;
    if (val_tokens.size() >= 2) {
        size_t end = val_tokens.size();
        if (val_tokens[end - 1].kind == CssTokenKind::kIdent &&
            util::ascii_iequals(val_tokens[end - 1].value, "important")) {
            size_t bang = end - 1;
            while (bang > 0 && val_tokens[bang - 1].kind == CssTokenKind::kWhitespace) --bang;
            if (bang > 0 && is_delim(val_tokens[bang - 1], '!')) {
                important = true;
                val_tokens.erase(val_tokens.begin() + static_cast<std::ptrdiff_t>(bang - 1),
                                 val_tokens.end());
                while (!val_tokens.empty() &&
                       val_tokens.back().kind == CssTokenKind::kWhitespace) {
                    val_tokens.pop_back();
                }
            }
        }
    }
    if (val_tokens.empty()) {
        ++errors_;
        return std::nullopt;
    }

    if (!is_custom) {
        // Standard CSS keywords in property values are ASCII case-insensitive;
        // custom property values preserve author case verbatim.
        for (auto& tok : val_tokens) {
            // Custom property names (--Foo) are case-sensitive even inside var().
            if (tok.kind == CssTokenKind::kIdent && !tok.value.starts_with("--")) {
                tok.value = util::to_ascii_lower(tok.value);
            }
        }
    }
    auto value = tokens_to_value(val_tokens);
    if (!value) {
        ++errors_;
        return std::nullopt;
    }
    std::vector<Declaration> expanded;
    if (!append_expanded_declaration(prop, *value, important, expanded)) {
        ++errors_;
        return std::nullopt;
    }
    return expanded;
}

bool CssParser::append_expanded_declaration(std::string_view property, const CssValue& value,
                                            bool important, std::vector<Declaration>& out) {
    auto emit = [&](PropertyId id, const CssValue& v, std::string custom = "") -> bool {
        if (!validate_value(id, v)) return false;
        Declaration d;
        d.id = id;
        d.custom_name = std::move(custom);
        d.value = v;
        // Canonicalize named colors / hex keywords into concrete Color values in
        // the CSSOM (currentcolor and CSS-wide keywords stay symbolic).
        if (spec_of(id).value_class == ValueClass::kColor && !is_global_keyword(v) &&
            !is_css_keyword(v, "currentcolor")) {
            if (auto concrete = resolve_concrete_color(v)) d.value = *concrete;
        }
        d.important = important;
        out.push_back(std::move(d));
        return true;
    };
    auto emit_all = [&](std::initializer_list<PropertyId> ids, const CssValue& v) -> bool {
        bool ok = true;
        for (PropertyId id : ids) ok = emit(id, v) && ok;
        return ok;
    };

    if (property.size() > 2 && property.substr(0, 2) == "--") {
        return emit(PropertyId::kCustomProperty, value, std::string(property));
    }

    // Global CSS-wide keywords apply verbatim to any shorthand's longhands.
    const bool global = is_global_keyword(value);
    using P = PropertyId;

    auto expand_4 = [&](std::array<P, 4> ids) -> bool {
        const auto items = unwrap_space_list(value);
        if (items.size() < 1 || items.size() > 4) return false;
        CssValue t, r, b, l;
        t = items[0];
        r = items.size() >= 2 ? items[1] : items[0];
        b = items.size() >= 3 ? items[2] : items[0];
        l = items.size() >= 4 ? items[3] : r;
        return emit(ids[0], t) && emit(ids[1], r) && emit(ids[2], b) && emit(ids[3], l);
    };

    if (property == "margin") {
        if (global) return emit_all({P::kMarginTop, P::kMarginRight, P::kMarginBottom, P::kMarginLeft}, value);
        return expand_4({P::kMarginTop, P::kMarginRight, P::kMarginBottom, P::kMarginLeft});
    }
    if (property == "padding") {
        if (global) return emit_all({P::kPaddingTop, P::kPaddingRight, P::kPaddingBottom, P::kPaddingLeft}, value);
        return expand_4({P::kPaddingTop, P::kPaddingRight, P::kPaddingBottom, P::kPaddingLeft});
    }
    if (property == "border-width") {
        if (global) return emit_all({P::kBorderTopWidth, P::kBorderRightWidth, P::kBorderBottomWidth, P::kBorderLeftWidth}, value);
        return expand_4({P::kBorderTopWidth, P::kBorderRightWidth, P::kBorderBottomWidth, P::kBorderLeftWidth});
    }
    if (property == "border-style") {
        if (global) return emit_all({P::kBorderTopStyle, P::kBorderRightStyle, P::kBorderBottomStyle, P::kBorderLeftStyle}, value);
        return expand_4({P::kBorderTopStyle, P::kBorderRightStyle, P::kBorderBottomStyle, P::kBorderLeftStyle});
    }
    if (property == "border-color") {
        if (global) return emit_all({P::kBorderTopColor, P::kBorderRightColor, P::kBorderBottomColor, P::kBorderLeftColor}, value);
        return expand_4({P::kBorderTopColor, P::kBorderRightColor, P::kBorderBottomColor, P::kBorderLeftColor});
    }

    if (property == "border" || property == "border-top" || property == "border-right" ||
        property == "border-bottom" || property == "border-left") {
        std::vector<P> widths{P::kBorderTopWidth, P::kBorderRightWidth, P::kBorderBottomWidth, P::kBorderLeftWidth};
        std::vector<P> styles{P::kBorderTopStyle, P::kBorderRightStyle, P::kBorderBottomStyle, P::kBorderLeftStyle};
        std::vector<P> colors{P::kBorderTopColor, P::kBorderRightColor, P::kBorderBottomColor, P::kBorderLeftColor};
        if (property != "border") {
            const size_t side = property == "border-top" ? 0 : property == "border-right" ? 1 : property == "border-bottom" ? 2 : 3;
            widths = {widths[side]};
            styles = {styles[side]};
            colors = {colors[side]};
        }
        if (global) {
            for (size_t s = 0; s < widths.size(); ++s) {
                emit(widths[s], value);
                emit(styles[s], value);
                emit(colors[s], value);
            }
            return true;
        }
        std::optional<CssValue> w, st, col;
        for (const auto& item : unwrap_space_list(value)) {
            if (validate_value(P::kBorderTopStyle, item)) {
                if (st) return false;
                st = item;
            } else if (validate_value(P::kBorderTopWidth, item)) {
                if (w) return false;
                w = item;
            } else if (validate_value(P::kBorderTopColor, item)) {
                if (col) return false;
                col = item;
            } else {
                return false;
            }
        }
        const CssValue def_w = w.value_or(CssValue(Keyword{"medium"}));
        const CssValue def_s = st.value_or(CssValue(Keyword{"none"}));
        const CssValue def_c = col.value_or(CssValue(Keyword{"currentcolor"}));
        for (size_t s = 0; s < widths.size(); ++s) {
            if (!emit(widths[s], def_w) || !emit(styles[s], def_s) || !emit(colors[s], def_c)) return false;
        }
        return true;
    }

    if (property == "background") {
        if (global) return emit(P::kBackgroundColor, value);
        std::optional<CssValue> color;
        static constexpr std::string_view kBgKeywords[] = {
            "none", "repeat", "repeat-x", "repeat-y", "no-repeat", "space", "round",
            "scroll", "fixed", "local", "left", "right", "top", "bottom", "center",
            "cover", "contain", "border-box", "padding-box", "content-box", "auto", "/"};
        for (const auto& item : unwrap_space_list(value)) {
            if (validate_value(P::kBackgroundColor, item)) {
                if (color) return false;  // two colors would be invalid in single-layer subset
                color = item;
            } else if (const auto* kw = toy::css::get_if<Keyword>(&item)) {
                if (std::find(std::begin(kBgKeywords), std::end(kBgKeywords), kw->name) ==
                    std::end(kBgKeywords)) return false;
            } else if (toy::css::holds_alternative<FunctionValue>(item) || is_length_like(item)) {
                // url()/gradients/positions accepted and ignored beyond background-color
            } else {
                return false;
            }
        }
        return emit(P::kBackgroundColor, color.value_or(CssValue(Color::transparent())));
    }

    if (property == "font") {
        if (global) {
            return emit_all({P::kFontStyle, P::kFontWeight, P::kFontSize, P::kLineHeight, P::kFontFamily}, value);
        }
        auto items = unwrap_space_list(value);
        // unwrap_space_list splits on spaces, which would split multi-word unquoted
        // font families; re-split from comma list when needed below.
        (void)items;
        const auto* comma_list = toy::css::get_if<ListValue>(&value);
        std::vector<CssValue> before_comma;
        std::vector<CssValue> family_groups;
        if (comma_list && comma_list->comma_separated) {
            before_comma = unwrap_space_list(comma_list->items.front());
            family_groups.assign(comma_list->items.begin(), comma_list->items.end());
        } else {
            before_comma = unwrap_space_list(value);
            family_groups.push_back(value);
        }

        CssValue style = Keyword{"normal"};
        CssValue weight = Keyword{"normal"};
        CssValue line_height = Keyword{"normal"};
        size_t idx = 0;
        bool seen_style = false, seen_weight = false;
        while (idx < before_comma.size()) {
            const auto& it = before_comma[idx];
            if (validate_value(P::kFontSize, it) && !is_css_keyword(it, "normal")) break;
            if (is_css_keyword(it, "normal")) {
                ++idx;
                continue;
            }
            if (!seen_style && validate_value(P::kFontStyle, it)) {
                style = it;
                seen_style = true;
                ++idx;
                continue;
            }
            if (!seen_weight && validate_value(P::kFontWeight, it)) {
                weight = it;
                seen_weight = true;
                ++idx;
                continue;
            }
            if (is_css_keyword(it, "small-caps")) { ++idx; continue; }
            return false;
        }
        if (idx >= before_comma.size() || !validate_value(P::kFontSize, before_comma[idx])) return false;
        const CssValue size = before_comma[idx++];
        if (idx < before_comma.size() && is_css_keyword(before_comma[idx], "/")) {
            ++idx;
            if (idx >= before_comma.size() || !validate_value(P::kLineHeight, before_comma[idx])) return false;
            line_height = before_comma[idx++];
        }
        if (idx >= before_comma.size()) return false;  // font-family required

        // Rebuild font-family from remaining tokens in first group + subsequent comma groups.
        std::vector<CssValue> fams;
        std::string first_fam;
        for (size_t k = idx; k < before_comma.size(); ++k) {
            if (!first_fam.empty()) first_fam.push_back(' ');
            if (const auto* s = toy::css::get_if<StringValue>(&before_comma[k])) first_fam += s->value;
            else if (const auto* kw = toy::css::get_if<Keyword>(&before_comma[k])) first_fam += kw->name;
            else return false;
        }
        fams.push_back(StringValue{first_fam});
        for (size_t g = 1; g < family_groups.size(); ++g) {
            std::string name;
            for (const auto& part : unwrap_space_list(family_groups[g])) {
                if (!name.empty()) name.push_back(' ');
                if (const auto* s = toy::css::get_if<StringValue>(&part)) name += s->value;
                else if (const auto* kw = toy::css::get_if<Keyword>(&part)) name += kw->name;
                else return false;
            }
            fams.push_back(StringValue{name});
        }
        emit(P::kFontStyle, style);
        emit(P::kFontWeight, weight);
        emit(P::kFontSize, size);
        emit(P::kLineHeight, line_height);
        return emit(P::kFontFamily, ListValue{std::move(fams), true});
    }

    if (property == "text-decoration") {
        if (global) return emit(P::kTextDecorationLine, value);
        std::vector<CssValue> lines;
        for (const auto& item : unwrap_space_list(value)) {
            if (validate_value(P::kTextDecorationLine, item) && !is_css_keyword(item, "none")) {
                lines.push_back(item);
            } else if (is_css_keyword(item, "none")) {
                if (unwrap_space_list(value).size() == 1) return emit(P::kTextDecorationLine, item);
                return false;
            } else if (resolve_concrete_color(item) ||
                       is_css_keyword(item, "solid") || is_css_keyword(item, "double") ||
                       is_css_keyword(item, "dotted") || is_css_keyword(item, "dashed") ||
                       is_css_keyword(item, "wavy")) {
                continue;  // decoration color/style accepted, not painted separately
            } else {
                return false;
            }
        }
        if (lines.empty()) return false;
        if (lines.size() == 1) return emit(P::kTextDecorationLine, lines.front());
        return emit(P::kTextDecorationLine, ListValue{std::move(lines), false});
    }

    if (property == "list-style") {
        if (global) return emit(P::kListStyleType, value);
        for (const auto& item : unwrap_space_list(value)) {
            if (validate_value(P::kListStyleType, item)) return emit(P::kListStyleType, item);
        }
        return emit(P::kListStyleType, Keyword{"disc"});
    }

    if (property == "font-family") {
        // Normalize unquoted multi-ident families: Times New Roman -> "Times New Roman".
        if (global) return emit(P::kFontFamily, value);
        std::vector<CssValue> groups;
        if (const auto* cl = toy::css::get_if<ListValue>(&value); cl && cl->comma_separated) {
            groups = cl->items;
        } else {
            groups = {value};
        }
        std::vector<CssValue> fams;
        for (const auto& g : groups) {
            if (const auto* s = toy::css::get_if<StringValue>(&g)) {
                fams.push_back(*s);
                continue;
            }
            std::string name;
            for (const auto& part : unwrap_space_list(g)) {
                const auto* kw = toy::css::get_if<Keyword>(&part);
                if (!kw) return false;
                if (!name.empty()) name.push_back(' ');
                name += kw->name;
            }
            if (name.empty()) return false;
            fams.push_back(StringValue{name});
        }
        return emit(P::kFontFamily, ListValue{std::move(fams), true});
    }

    const PropertySpec* spec = find_property(property);
    if (!spec || spec->id == P::kCustomProperty) return false;  // unknown property ignored
    return emit(spec->id, value);
}

Stylesheet parse_css(std::string_view source, std::string source_url) {
    profile::ScopedTimer timer(&profile::PipelineProfile::css_parse_ms);
    CssParser parser(source);
    return parser.parse_stylesheet(std::move(source_url));
}

std::vector<Declaration> parse_inline_style(std::string_view source) {
    CssParser parser(source);
    return parser.parse_declaration_list();
}

std::optional<std::vector<ComplexSelector>> parse_selectors(std::string_view source) {
    CssParser parser(source);
    return parser.parse_selector_list();
}

namespace {

void dump_declarations(std::ostringstream& os, const std::vector<Declaration>& decls,
                       std::string_view indent) {
    for (const auto& d : decls) {
        const std::string_view name = d.id == PropertyId::kCustomProperty
                                          ? std::string_view(d.custom_name)
                                          : spec_of(d.id).name;
        os << indent << name << ": " << value_to_string(d.value)
           << (d.important ? " !important" : "") << "\n";
    }
}

void dump_rules(std::ostringstream& os, const std::vector<RuleWrapper>& rules,
                std::string_view indent) {
    for (const auto& w : rules) {
        if (const auto* sr = std::get_if<StyleRule>(&w.data)) {
            for (size_t i = 0; i < sr->selectors.size(); ++i) {
                if (i > 0) os << ",\n" << indent;
                os << indent << sr->selectors[i].to_string()
                   << "  /* specificity " << sr->selectors[i].specificity.to_string() << " */";
            }
            os << "  [order=" << sr->order << "] {\n";
            dump_declarations(os, sr->declarations, std::string(indent) + "  ");
            os << indent << "}\n";
        } else if (const auto* mr = std::get_if<MediaRule>(&w.data)) {
            os << indent << "@media " << mr->query.to_string() << " {\n";
            dump_rules(os, mr->rules, std::string(indent) + "  ");
            os << indent << "}\n";
        } else if (const auto* ir = std::get_if<ImportRule>(&w.data)) {
            os << indent << "@import \"" << ir->url << "\"";
            if (ir->media) os << " " << ir->media->to_string();
            os << ";\n";
        }
    }
}

}  // namespace

std::string stylesheet_to_debug_string(const Stylesheet& sheet) {
    std::ostringstream os;
    if (!sheet.source_url.empty()) os << "/* source: " << sheet.source_url << " */\n";
    os << "/* rules=" << sheet.rules.size() << " parse_errors=" << sheet.parse_errors << " */\n";
    dump_rules(os, sheet.rules, "");
    return os.str();
}

}  // namespace toy::css

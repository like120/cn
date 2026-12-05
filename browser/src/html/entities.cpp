#include "toy/html/entities.hpp"

#include <algorithm>
#include <array>
#include <cstdint>

#include "toy/util/string.hpp"

namespace toy::html {

namespace {

#define U8(x) std::string_view(x)
// Sorted by name for binary search; longest-prefix candidates checked on hit.
// Covers HTML4 full common set + frequent HTML5 typography/math entities.
constexpr NamedEntity kEntities[] = {
    {"AMP", U8("&"), true},
    {"Aacute", U8("Á"), false},
    {"Acirc", U8("Â"), false},
    {"Agrave", U8("À"), false},
    {"Alpha", U8("Α"), false},
    {"Aring", U8("Å"), false},
    {"Atilde", U8("Ã"), false},
    {"Auml", U8("Ä"), false},
    {"Beta", U8("Β"), false},
    {"COPY", U8("©"), true},
    {"Ccedil", U8("Ç"), false},
    {"Chi", U8("Χ"), false},
    {"Dagger", U8("‡"), false},
    {"Delta", U8("Δ"), false},
    {"ETH", U8("Ð"), false},
    {"Eacute", U8("É"), false},
    {"Ecirc", U8("Ê"), false},
    {"Egrave", U8("È"), false},
    {"Epsilon", U8("Ε"), false},
    {"Eta", U8("Η"), false},
    {"Euml", U8("Ë"), false},
    {"GT", U8(">"), true},
    {"Gamma", U8("Γ"), false},
    {"Iacute", U8("Í"), false},
    {"Icirc", U8("Î"), false},
    {"Igrave", U8("Ì"), false},
    {"Iota", U8("Ι"), false},
    {"Iuml", U8("Ï"), false},
    {"Kappa", U8("Κ"), false},
    {"LT", U8("<"), true},
    {"Lambda", U8("Λ"), false},
    {"Mu", U8("Μ"), false},
    {"Ntilde", U8("Ñ"), false},
    {"Nu", U8("Ν"), false},
    {"OElig", U8("Œ"), false},
    {"Oacute", U8("Ó"), false},
    {"Ocirc", U8("Ô"), false},
    {"Ograve", U8("Ò"), false},
    {"Omega", U8("Ω"), false},
    {"Omicron", U8("Ο"), false},
    {"Oslash", U8("Ø"), false},
    {"Otilde", U8("Õ"), false},
    {"Ouml", U8("Ö"), false},
    {"Phi", U8("Φ"), false},
    {"Pi", U8("Π"), false},
    {"Prime", U8("″"), false},
    {"Psi", U8("Ψ"), false},
    {"QUOT", U8("\""), true},
    {"REG", U8("®"), true},
    {"Rho", U8("Ρ"), false},
    {"Scaron", U8("Š"), false},
    {"Sigma", U8("Σ"), false},
    {"THORN", U8("Þ"), false},
    {"Tau", U8("Τ"), false},
    {"Theta", U8("Θ"), false},
    {"Uacute", U8("Ú"), false},
    {"Ucirc", U8("Û"), false},
    {"Ugrave", U8("Ù"), false},
    {"Upsilon", U8("Υ"), false},
    {"Uuml", U8("Ü"), false},
    {"Xi", U8("Ξ"), false},
    {"Yacute", U8("Ý"), false},
    {"Yuml", U8("Ÿ"), false},
    {"Zeta", U8("Ζ"), false},
    {"aacute", U8("á"), false},
    {"acirc", U8("â"), false},
    {"acute", U8("´"), true},
    {"aelig", U8("æ"), true},
    {"agrave", U8("à"), true},
    {"alefsym", U8("ℵ"), false},
    {"alpha", U8("α"), false},
    {"amp", U8("&"), true},
    {"and", U8("∧"), false},
    {"ang", U8("∠"), false},
    {"apos", U8("'"), false},
    {"aring", U8("å"), true},
    {"asymp", U8("≈"), false},
    {"atilde", U8("ã"), true},
    {"auml", U8("ä"), true},
    {"bdquo", U8("„"), false},
    {"beta", U8("β"), false},
    {"brvbar", U8("¦"), true},
    {"bull", U8("•"), false},
    {"cap", U8("∩"), false},
    {"ccedil", U8("ç"), true},
    {"cedil", U8("¸"), true},
    {"cent", U8("¢"), true},
    {"check", U8("✓"), false},
    {"chi", U8("χ"), false},
    {"circ", U8("ˆ"), false},
    {"clubs", U8("♣"), false},
    {"cong", U8("≅"), false},
    {"copy", U8("©"), true},
    {"crarr", U8("↵"), false},
    {"cup", U8("∪"), false},
    {"curren", U8("¤"), true},
    {"dArr", U8("⇓"), false},
    {"dagger", U8("†"), false},
    {"darr", U8("↓"), false},
    {"deg", U8("°"), true},
    {"delta", U8("δ"), false},
    {"diams", U8("♦"), false},
    {"divide", U8("÷"), true},
    {"eacute", U8("é"), true},
    {"ecirc", U8("ê"), true},
    {"egrave", U8("è"), true},
    {"empty", U8("∅"), false},
    {"emsp", U8("\xE2\x80\x83"), false},
    {"ensp", U8("\xE2\x80\x82"), false},
    {"epsilon", U8("ε"), false},
    {"equiv", U8("≡"), false},
    {"eta", U8("η"), false},
    {"eth", U8("ð"), true},
    {"euml", U8("ë"), true},
    {"euro", U8("€"), false},
    {"exist", U8("∃"), false},
    {"fnof", U8("ƒ"), false},
    {"forall", U8("∀"), false},
    {"frac12", U8("½"), true},
    {"frac14", U8("¼"), true},
    {"frac34", U8("¾"), true},
    {"frasl", U8("⁄"), false},
    {"gamma", U8("γ"), false},
    {"ge", U8("≥"), false},
    {"gt", U8(">"), true},
    {"hArr", U8("⇔"), false},
    {"harr", U8("↔"), false},
    {"hearts", U8("♥"), false},
    {"hellip", U8("…"), false},
    {"iacute", U8("í"), true},
    {"icirc", U8("î"), true},
    {"iexcl", U8("¡"), true},
    {"igrave", U8("ì"), true},
    {"image", U8("ℑ"), false},
    {"infin", U8("∞"), false},
    {"int", U8("∫"), false},
    {"iota", U8("ι"), false},
    {"iquest", U8("¿"), true},
    {"isin", U8("∈"), false},
    {"iuml", U8("ï"), true},
    {"kappa", U8("κ"), false},
    {"lArr", U8("⇐"), false},
    {"lambda", U8("λ"), false},
    {"lang", U8("〈"), false},
    {"laquo", U8("«"), true},
    {"larr", U8("←"), false},
    {"lceil", U8("⌈"), false},
    {"ldquo", U8("“"), false},
    {"le", U8("≤"), false},
    {"lfloor", U8("⌊"), false},
    {"lowast", U8("∗"), false},
    {"loz", U8("◊"), false},
    {"lrm", U8("\xE2\x80\x8E"), false},
    {"lsaquo", U8("‹"), false},
    {"lsquo", U8("‘"), false},
    {"lt", U8("<"), true},
    {"macr", U8("¯"), true},
    {"mdash", U8("—"), false},
    {"micro", U8("µ"), true},
    {"middot", U8("·"), true},
    {"minus", U8("−"), false},
    {"mu", U8("μ"), false},
    {"nabla", U8("∇"), false},
    {"nbsp", U8("\xC2\xA0"), true},
    {"ndash", U8("–"), false},
    {"ne", U8("≠"), false},
    {"ni", U8("∋"), false},
    {"not", U8("¬"), true},
    {"notin", U8("∉"), false},
    {"nsub", U8("⊄"), false},
    {"ntilde", U8("ñ"), true},
    {"nu", U8("ν"), false},
    {"oacute", U8("ó"), true},
    {"ocirc", U8("ô"), true},
    {"oelig", U8("œ"), false},
    {"ograve", U8("ò"), true},
    {"oline", U8("‾"), false},
    {"omega", U8("ω"), false},
    {"omicron", U8("ο"), false},
    {"oplus", U8("⊕"), false},
    {"or", U8("∨"), false},
    {"ordf", U8("ª"), true},
    {"ordm", U8("º"), true},
    {"oslash", U8("ø"), true},
    {"otilde", U8("õ"), true},
    {"otimes", U8("⊗"), false},
    {"ouml", U8("ö"), true},
    {"para", U8("¶"), true},
    {"part", U8("∂"), false},
    {"permil", U8("‰"), false},
    {"perp", U8("⊥"), false},
    {"phi", U8("φ"), false},
    {"pi", U8("π"), false},
    {"piv", U8("ϖ"), false},
    {"plusmn", U8("±"), true},
    {"pound", U8("£"), true},
    {"prime", U8("′"), false},
    {"prod", U8("∏"), false},
    {"prop", U8("∝"), false},
    {"psi", U8("ψ"), false},
    {"quot", U8("\""), true},
    {"rArr", U8("⇒"), false},
    {"radic", U8("√"), false},
    {"rang", U8("〉"), false},
    {"raquo", U8("»"), true},
    {"rarr", U8("→"), false},
    {"rceil", U8("⌉"), false},
    {"rdquo", U8("”"), false},
    {"real", U8("ℜ"), false},
    {"reg", U8("®"), true},
    {"rfloor", U8("⌋"), false},
    {"rho", U8("ρ"), false},
    {"rlm", U8("\xE2\x80\x8F"), false},
    {"rsaquo", U8("›"), false},
    {"rsquo", U8("’"), false},
    {"sbquo", U8("‚"), false},
    {"scaron", U8("š"), false},
    {"sdot", U8("⋅"), false},
    {"sect", U8("§"), true},
    {"shy", U8("\xC2\xAD"), true},
    {"sigma", U8("σ"), false},
    {"sigmaf", U8("ς"), false},
    {"sim", U8("∼"), false},
    {"spades", U8("♠"), false},
    {"sub", U8("⊂"), false},
    {"sube", U8("⊆"), false},
    {"sum", U8("∑"), false},
    {"sup", U8("⊃"), false},
    {"sup1", U8("¹"), true},
    {"sup2", U8("²"), true},
    {"sup3", U8("³"), true},
    {"supe", U8("⊇"), false},
    {"szlig", U8("ß"), true},
    {"tau", U8("τ"), false},
    {"there4", U8("∴"), false},
    {"theta", U8("θ"), false},
    {"thetasym", U8("ϑ"), false},
    {"thinsp", U8("\xE2\x80\x89"), false},
    {"thorn", U8("þ"), true},
    {"tilde", U8("˜"), false},
    {"times", U8("×"), true},
    {"trade", U8("™"), false},
    {"uArr", U8("⇑"), false},
    {"uacute", U8("ú"), true},
    {"uarr", U8("↑"), false},
    {"ucirc", U8("û"), true},
    {"ugrave", U8("ù"), true},
    {"uml", U8("¨"), true},
    {"upsih", U8("ϒ"), false},
    {"upsilon", U8("υ"), false},
    {"uuml", U8("ü"), true},
    {"weierp", U8("℘"), false},
    {"xi", U8("ξ"), false},
    {"yacute", U8("ý"), true},
    {"yen", U8("¥"), true},
    {"yuml", U8("ÿ"), true},
    {"zeta", U8("ζ"), false},
    {"zwj", U8("\xE2\x80\x8D"), false},
    {"zwnj", U8("\xE2\x80\x8C"), false},
};
#undef U8

consteval bool entities_sorted_by_first_char() {
    for (size_t i = 1; i < std::size(kEntities); ++i) {
        if (kEntities[i - 1].name.front() > kEntities[i].name.front()) return false;
    }
    return true;
}
static_assert(entities_sorted_by_first_char(), "Named entities must be sorted by first byte");

// WHATWG §13.2.5.80 numeric character reference end state: C1 control replacements.
uint32_t replace_c1_control(uint32_t cp) {
    static constexpr std::array<uint16_t, 32> kTable = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
    if (cp >= 0x80 && cp <= 0x9F) return kTable[cp - 0x80];
    return cp;
}

}  // namespace

std::string consume_character_reference(std::string_view input, bool in_attribute, size_t& consumed) {
    consumed = 0;
    if (input.empty()) return {};
    if (input[0] == '\t' || input[0] == '\n' || input[0] == '\f' || input[0] == ' ' ||
        input[0] == '<' || input[0] == '&') {
        return {};
    }

    // Numeric character reference: &#123; or &#x1F600;
    if (input.size() >= 2 && input[0] == '#') {
        size_t pos = 1;
        bool hex = false;
        if (pos < input.size() && (input[pos] == 'x' || input[pos] == 'X')) {
            hex = true;
            ++pos;
        }
        const size_t digits_start = pos;
        uint32_t cp = 0;
        while (pos < input.size()) {
            const int d = hex ? util::hex_value(input[pos])
                              : (util::is_ascii_digit(input[pos]) ? input[pos] - '0' : -1);
            if (d < 0) break;
            cp = cp > 0x110000 ? 0x110000 : cp * (hex ? 16u : 10u) + static_cast<uint32_t>(d);
            ++pos;
        }
        if (pos == digits_start) return {};  // no digits: literal "&#"
        if (pos < input.size() && input[pos] == ';') ++pos;
        consumed = pos;
        std::string out;
        util::append_utf8(out, replace_c1_control(cp));
        return out;
    }

    if (!util::is_ascii_alnum(input[0])) return {};

    // Find candidate window [first_char] in the sorted table, then longest match.
    const auto begin = std::begin(kEntities);
    const auto end = std::end(kEntities);
    auto it = std::lower_bound(begin, end, input[0], [](const NamedEntity& e, char c) {
        return e.name.front() < c;
    });
    const NamedEntity* best = nullptr;
    bool best_has_semi = false;
    for (; it != end && it->name.front() == input[0]; ++it) {
        const size_t len = it->name.size();
        if (len <= input.size() && input.substr(0, len) == it->name) {
            const bool has_semi = (len < input.size() && input[len] == ';');
            if (!has_semi && !it->legacy_no_semicolon) continue;
            if (!best || len > best->name.size() || (len == best->name.size() && has_semi)) {
                best = &*it;
                best_has_semi = has_semi;
            }
        }
    }
    if (!best) return {};
    const size_t len = best->name.size();
    if (!best_has_semi && in_attribute && len < input.size() &&
        (input[len] == '=' || util::is_ascii_alnum(input[len]))) {
        return {};  // HTML5 attribute-value legacy exception
    }
    consumed = len + (best_has_semi ? 1 : 0);
    return std::string(best->utf8);
}

}  // namespace toy::html

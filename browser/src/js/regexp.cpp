#include "toy/js/vm.hpp"

#include <algorithm>
#include <cctype>
#include <functional>

#include "toy/util/string.hpp"

namespace toy::js {

namespace {

struct MatchState {
    const std::u16string& input;
    std::vector<std::optional<std::pair<size_t, size_t>>>& groups;
    bool ignore_case = false;
    bool multiline = false;
    bool dot_all = false;
    uint64_t budget = 250000;
};

using Cont = std::function<bool(MatchState&, size_t)>;
using Matcher = std::function<bool(MatchState&, size_t, const Cont&)>;

char16_t fold(char16_t c, bool icase) {
    if (!icase) return c;
    if (c >= u'A' && c <= u'Z') return static_cast<char16_t>(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return static_cast<char16_t>(c + 32);
    return c;
}

bool is_word(char16_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_';
}

bool is_digit(char16_t c) { return c >= u'0' && c <= u'9'; }

bool is_space(char16_t c) {
    return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r' || c == u'\v' || c == u'\f' ||
           c == 0x00A0 || c == 0xFEFF || c == 0x2028 || c == 0x2029 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0x1680;
}

struct ClassRange {
    char16_t lo = 0, hi = 0;
    int cls = 0;  // 1=digit, 2=word, 3=space (negated via <0)
};

struct RegexCompiler {
    std::u16string pat;
    size_t pos = 0;
    bool icase = false, multiline = false, dotall = false;
    int group_count = 0;
    std::string error;

    bool eof() const { return pos >= pat.size(); }
    char16_t peek(size_t k = 0) const { return pos + k < pat.size() ? pat[pos + k] : 0; }
    char16_t take() { return pos < pat.size() ? pat[pos++] : 0; }
    bool eat(char16_t c) {
        if (peek() == c) {
            ++pos;
            return true;
        }
        return false;
    }

    Matcher disjunction() {
        std::vector<Matcher> alts;
        alts.push_back(sequence());
        while (eat(u'|') && error.empty()) alts.push_back(sequence());
        if (alts.size() == 1) return alts[0];
        return [alts](MatchState& st, size_t p, const Cont& k) {
            for (const auto& alt : alts) {
                if (alt(st, p, k)) return true;
            }
            return false;
        };
    }

    Matcher sequence() {
        std::vector<Matcher> terms;
        while (!eof() && peek() != u'|' && peek() != u')' && error.empty()) {
            terms.push_back(term());
        }
        return [terms](MatchState& st, size_t p, const Cont& k) {
            std::function<bool(size_t, size_t)> run = [&](size_t idx, size_t cur) {
                if (!st.budget) return false;
                if (--st.budget == 0) return false;
                if (idx == terms.size()) return k(st, cur);
                return terms[idx](st, cur, [&, idx](MatchState&, size_t np) {
                    return run(idx + 1, np);
                });
            };
            return run(0, p);
        };
    }

    Matcher term() {
        const char16_t c = peek();
        if (c == u'^') {
            take();
            return [](MatchState& st, size_t p, const Cont& k) {
                const bool ok = p == 0 || (st.multiline &&
                                           (st.input[p - 1] == u'\n' || st.input[p - 1] == u'\r' ||
                                            st.input[p - 1] == 0x2028 || st.input[p - 1] == 0x2029));
                return ok && k(st, p);
            };
        }
        if (c == u'$') {
            take();
            return [](MatchState& st, size_t p, const Cont& k) {
                const size_t n = st.input.size();
                const bool ok = p == n || (st.multiline &&
                                           (st.input[p] == u'\n' || st.input[p] == u'\r' ||
                                            st.input[p] == 0x2028 || st.input[p] == 0x2029));
                return ok && k(st, p);
            };
        }
        if (c == u'\\' && (peek(1) == u'b' || peek(1) == u'B')) {
            take();
            const bool neg = take() == u'B';
            return [neg](MatchState& st, size_t p, const Cont& k) {
                const bool before = p > 0 && is_word(st.input[p - 1]);
                const bool after = p < st.input.size() && is_word(st.input[p]);
                const bool boundary = before != after;
                return (boundary != neg) && k(st, p);
            };
        }
        Matcher atom_m = atom();
        if (error.empty()) return quantify(atom_m);
        return atom_m;
    }

    Matcher quantify(Matcher inner) {
        size_t min_n = 0, max_n = 0;
        bool has_q = true;
        if (eat(u'*')) {
            min_n = 0;
            max_n = static_cast<size_t>(-1);
        } else if (eat(u'+')) {
            min_n = 1;
            max_n = static_cast<size_t>(-1);
        } else if (eat(u'?')) {
            min_n = 0;
            max_n = 1;
        } else if (peek() == u'{' && is_digit(peek(1))) {
            take();
            min_n = 0;
            while (is_digit(peek())) min_n = std::min<size_t>(10000, min_n * 10 + (take() - u'0'));
            if (eat(u',')) {
                if (is_digit(peek())) {
                    max_n = 0;
                    while (is_digit(peek())) max_n = std::min<size_t>(10000, max_n * 10 + (take() - u'0'));
                } else {
                    max_n = static_cast<size_t>(-1);
                }
            } else {
                max_n = min_n;
            }
            if (!eat(u'}') || max_n < min_n) {
                error = "invalid quantifier range";
                return inner;
            }
        } else {
            has_q = false;
        }
        if (!has_q) return inner;
        const bool greedy = !eat(u'?');
        return [inner, min_n, max_n, greedy](MatchState& st, size_t p, const Cont& k) {
            std::function<bool(size_t, size_t)> rep = [&](size_t count, size_t cur) {
                if (!st.budget || --st.budget == 0) return false;
                const bool can_more = count < max_n && max_n > 0;
                auto try_more = [&]() {
                    if (!can_more) return false;
                    return inner(st, cur, [&, count](MatchState&, size_t np) {
                        if (np == cur && count >= min_n) return false;  // empty-loop guard
                        return rep(count + 1, np);
                    });
                };
                auto try_rest = [&]() { return count >= min_n && k(st, cur); };
                return greedy ? (try_more() || try_rest()) : (try_rest() || try_more());
            };
            return rep(0, p);
        };
    }

    char16_t parse_escape_char(bool& is_backref, int& backref_idx) {
        is_backref = false;
        backref_idx = 0;
        const char16_t e = take();
        switch (e) {
            case u'n': return u'\n';
            case u'r': return u'\r';
            case u't': return u'\t';
            case u'v': return u'\v';
            case u'f': return u'\f';
            case u'0': return 0;
            case u'x': {
                uint32_t v = 0;
                for (int i = 0; i < 2 && util::hex_value(static_cast<char>(peek())) >= 0 && peek() < 128; ++i)
                    v = v * 16 + static_cast<uint32_t>(util::hex_value(static_cast<char>(take())));
                return static_cast<char16_t>(v);
            }
            case u'u': {
                uint32_t v = 0;
                for (int i = 0; i < 4 && peek() < 128 && util::hex_value(static_cast<char>(peek())) >= 0; ++i)
                    v = v * 16 + static_cast<uint32_t>(util::hex_value(static_cast<char>(take())));
                return static_cast<char16_t>(v);
            }
            case u'c': {
                if (peek()) return static_cast<char16_t>(take() % 32);
                return e;
            }
            default:
                if (e >= u'1' && e <= u'9') {
                    is_backref = true;
                    backref_idx = e - u'0';
                    return 0;
                }
                return e;
        }
    }

    static int class_escape(char16_t e) {
        switch (e) {
            case u'd': return 1;
            case u'D': return -1;
            case u'w': return 2;
            case u'W': return -2;
            case u's': return 3;
            case u'S': return -3;
            default: return 0;
        }
    }

    static bool match_class_code(int code, char16_t c) {
        const int a = std::abs(code);
        bool hit = a == 1 ? is_digit(c) : a == 2 ? is_word(c) : is_space(c);
        return code > 0 ? hit : !hit;
    }

    Matcher atom() {
        const char16_t c = take();
        if (c == u'.') {
            return [](MatchState& st, size_t p, const Cont& k) {
                if (p >= st.input.size()) return false;
                const char16_t ch = st.input[p];
                if (!st.dot_all && (ch == u'\n' || ch == u'\r' || ch == 0x2028 || ch == 0x2029))
                    return false;
                return k(st, p + 1);
            };
        }
        if (c == u'(') {
            bool capturing = true;
            bool look = false, look_neg = false;
            int gidx = 0;
            if (eat(u'?')) {
                if (eat(u':')) capturing = false;
                else if (eat(u'=')) { capturing = false; look = true; }
                else if (eat(u'!')) { capturing = false; look = true; look_neg = true; }
                else {
                    error = "unsupported group flag";
                    return {};
                }
            }
            if (capturing) gidx = ++group_count;
            Matcher body = disjunction();
            if (!eat(u')')) error = "unterminated group";
            if (look) {
                return [body, look_neg](MatchState& st, size_t p, const Cont& k) {
                    auto saved = st.groups;
                    const bool matched = body(st, p, [](MatchState&, size_t) { return true; });
                    st.groups = std::move(saved);
                    return (matched != look_neg) && k(st, p);
                };
            }
            if (!capturing) return body;
            return [body, gidx](MatchState& st, size_t p, const Cont& k) {
                return body(st, p, [gidx, p, &k](MatchState& s2, size_t np) {
                    auto saved = s2.groups[static_cast<size_t>(gidx)];
                    s2.groups[static_cast<size_t>(gidx)] = std::make_pair(p, np);
                    if (k(s2, np)) return true;
                    s2.groups[static_cast<size_t>(gidx)] = saved;
                    return false;
                });
            };
        }
        if (c == u'[') {
            const bool negated = eat(u'^');
            std::vector<ClassRange> ranges;
            bool first = true;
            while (!eof() && (peek() != u']' || first)) {
                first = false;
                char16_t lo = take();
                int cls = 0;
                if (lo == u'\\') {
                    const char16_t esc = peek();
                    cls = class_escape(esc);
                    if (cls != 0) {
                        take();
                        ranges.push_back(ClassRange{0, 0, cls});
                        continue;
                    }
                    bool br = false;
                    int bri = 0;
                    lo = parse_escape_char(br, bri);
                }
                if (peek() == u'-' && peek(1) != u']' && peek(1) != 0) {
                    take();
                    char16_t hi = take();
                    if (hi == u'\\') {
                        bool br = false;
                        int bri = 0;
                        hi = parse_escape_char(br, bri);
                    }
                    ranges.push_back(ClassRange{lo, hi, 0});
                } else {
                    ranges.push_back(ClassRange{lo, lo, 0});
                }
            }
            if (!eat(u']')) error = "unterminated character class";
            return [ranges, negated](MatchState& st, size_t p, const Cont& k) {
                if (p >= st.input.size()) return false;
                const char16_t ch = st.input[p];
                const char16_t fc = fold(ch, st.ignore_case);
                bool hit = false;
                for (const auto& r : ranges) {
                    if (r.cls != 0) {
                        if (match_class_code(r.cls, ch)) { hit = true; break; }
                    } else if ((ch >= r.lo && ch <= r.hi) ||
                               (st.ignore_case && fc >= fold(r.lo, true) && fc <= fold(r.hi, true))) {
                        hit = true;
                        break;
                    }
                }
                return (hit != negated) && k(st, p + 1);
            };
        }
        if (c == u'\\') {
            if (eof()) {
                error = "trailing backslash";
                return {};
            }
            const int cls = class_escape(peek());
            if (cls != 0) {
                take();
                return [cls](MatchState& st, size_t p, const Cont& k) {
                    return p < st.input.size() && match_class_code(cls, st.input[p]) && k(st, p + 1);
                };
            }
            bool br = false;
            int bri = 0;
            const char16_t lit = parse_escape_char(br, bri);
            if (br) {
                return [bri](MatchState& st, size_t p, const Cont& k) {
                    if (bri >= static_cast<int>(st.groups.size()) ||
                        !st.groups[static_cast<size_t>(bri)]) {
                        return k(st, p);
                    }
                    const auto [gs, ge] = *st.groups[static_cast<size_t>(bri)];
                    const size_t len = ge - gs;
                    if (p + len > st.input.size()) return false;
                    for (size_t i = 0; i < len; ++i) {
                        if (fold(st.input[gs + i], st.ignore_case) !=
                            fold(st.input[p + i], st.ignore_case))
                            return false;
                    }
                    return k(st, p + len);
                };
            }
            return literal_matcher(lit);
        }
        if (c == u'*' || c == u'+' || c == u'?') {
            error = "nothing to repeat";
            return {};
        }
        return literal_matcher(c);
    }

    Matcher literal_matcher(char16_t lit) {
        return [lit](MatchState& st, size_t p, const Cont& k) {
            return p < st.input.size() && fold(st.input[p], st.ignore_case) == fold(lit, st.ignore_case) &&
                   k(st, p + 1);
        };
    }
};

struct CompiledRegex {
    Matcher root;
    int groups = 0;
    bool icase = false, multiline = false, dotall = false;
};

}  // namespace

std::shared_ptr<void> compile_regexp(std::string_view pattern, std::string_view flags,
                                     std::string& error) {
    RegexCompiler rc;
    rc.pat = utf8_to_u16(pattern);
    for (char f : flags) {
        if (f == 'i') rc.icase = true;
        else if (f == 'm') rc.multiline = true;
        else if (f == 's') rc.dotall = true;
        else if (f == 'g' || f == 'y' || f == 'u') {
            // g/y handled at exec site; u accepted (UTF-16 matching is already code-unit safe).
        } else {
            error = std::string("invalid regular expression flag '") + f + "'";
            return nullptr;
        }
    }
    auto cr = std::make_shared<CompiledRegex>();
    cr->icase = rc.icase;
    cr->multiline = rc.multiline;
    cr->dotall = rc.dotall;
    cr->root = rc.disjunction();
    cr->groups = rc.group_count;
    if (!rc.eof() && rc.error.empty()) rc.error = "unexpected ')' in pattern";
    if (!rc.error.empty()) {
        error = rc.error;
        return nullptr;
    }
    return cr;
}

RegexMatch regexp_exec(const void* compiled, std::string_view, std::string_view flags,
                       std::string_view input, size_t start_u16) {
    RegexMatch result;
    const auto* cr = static_cast<const CompiledRegex*>(compiled);
    if (!cr || !cr->root) return result;
    const std::u16string u = utf8_to_u16(input);
    const bool sticky = flags.find('y') != std::string_view::npos;
    std::vector<std::optional<std::pair<size_t, size_t>>> groups(
        static_cast<size_t>(cr->groups) + 1);
    MatchState st{u, groups, cr->icase, cr->multiline, cr->dotall, 250000};
    for (size_t p = std::min(start_u16, u.size()); p <= u.size(); ++p) {
        std::fill(groups.begin(), groups.end(), std::nullopt);
        st.budget = 250000;
        size_t end_pos = p;
        const bool ok = cr->root(st, p, [&](MatchState&, size_t ep) {
            end_pos = ep;
            return true;
        });
        if (ok) {
            result.matched = true;
            result.start = p;
            result.end = end_pos;
            result.captures.resize(groups.size());
            for (size_t g = 0; g < groups.size(); ++g) {
                if (groups[g]) {
                    const auto [gs, ge] = *groups[g];
                    result.captures[g] = u.substr(gs, ge - gs);
                }
            }
            return result;
        }
        if (sticky) break;
    }
    return result;
}

}  // namespace toy::js

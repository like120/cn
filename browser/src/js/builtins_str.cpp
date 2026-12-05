#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <set>

#include "toy/js/vm.hpp"
#include "toy/util/string.hpp"

namespace toy::js {

namespace {

constexpr std::string_view kSymIterator = "\x01Symbol.iterator";
constexpr std::string_view kSymToPrimitive = "\x01Symbol.toPrimitive";
constexpr std::string_view kSymHasInstance = "\x01Symbol.hasInstance";
constexpr std::string_view kSymToStringTag = "\x01Symbol.toStringTag";

double num_of(CallContext& ctx, Value v) {
    Completion c;
    const double d = ctx.vm.to_number(v, c);
    return d;
}

double int_of(CallContext& ctx, Value v) {
    Completion c;
    return ctx.vm.to_integer_or_infinity(v, c);
}

std::string str_of(CallContext& ctx, Value v) {
    Completion c;
    return ctx.vm.to_utf8(v, c);
}

std::u16string this_u16(CallContext& ctx) {
    Value t = ctx.this_val;
    if (t.is_string()) return utf8_to_u16(t.u.string->utf8);
    if (t.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&t.as_object()->data); bx && bx->primitive.is_string())
            return utf8_to_u16(bx->primitive.u.string->utf8);
    }
    if (t.is_nullish()) {
        ctx.vm.raise("TypeError", "String method called on null or undefined");
        return {};
    }
    return utf8_to_u16(str_of(ctx, t));
}

Value from_u16(CallContext& ctx, std::u16string_view u) {
    return ctx.vm.str_owned(u16_to_utf8(u));
}

size_t clamp_idx(double d, size_t len) {
    if (std::isnan(d) || d <= 0) return 0;
    if (d >= static_cast<double>(len)) return len;
    return static_cast<size_t>(d);
}

size_t rel_idx(double d, size_t len) {
    if (std::isnan(d)) return 0;
    if (d < 0) {
        const double p = static_cast<double>(len) + d;
        return p <= 0 ? 0 : static_cast<size_t>(p);
    }
    return clamp_idx(d, len);
}

// ---- String ----

Value native_string_ctor(CallContext& ctx) {
    Completion sc;
    Value s = ctx.args.empty() ? ctx.vm.str("") : ctx.vm.to_js_string(ctx.arg(0), sc);
    if (!ctx.new_target.is_undefined()) {
        Object* o = ctx.vm.new_object(ctx.vm.builtins.string_proto, ObjKind::kBoxedPrimitive);
        o->class_name = "String";
        o->data = BoxedData{s};
        ctx.vm.define_own(o, "length",
                          Property{Value(static_cast<double>(s.is_string() ? s.u.string->u16_length() : 0)),
                                   nullptr, nullptr, 0, false});
        return Value(o);
    }
    return s;
}

Value native_string_fromCharCode(CallContext& ctx) {
    std::u16string u;
    u.reserve(ctx.args.size());
    for (const Value& a : ctx.args) {
        Completion c;
        u.push_back(static_cast<char16_t>(ctx.vm.to_uint32(a, c) & 0xFFFFu));
    }
    return from_u16(ctx, u);
}

Value native_string_fromCodePoint(CallContext& ctx) {
    std::u16string u;
    for (const Value& a : ctx.args) {
        const double cp = num_of(ctx, a);
        if (cp < 0 || cp > 0x10FFFF || cp != std::floor(cp))
            return ctx.vm.raise("RangeError", "Invalid code point");
        if (cp >= 0x10000) {
            const uint32_t v = static_cast<uint32_t>(cp) - 0x10000;
            u.push_back(static_cast<char16_t>(0xD800 + (v >> 10)));
            u.push_back(static_cast<char16_t>(0xDC00 + (v & 0x3FF)));
        } else {
            u.push_back(static_cast<char16_t>(cp));
        }
    }
    return from_u16(ctx, u);
}

Value native_string_toString(CallContext& ctx) {
    if (ctx.this_val.is_string()) return ctx.this_val;
    if (ctx.this_val.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&ctx.this_val.as_object()->data);
            bx && bx->primitive.is_string())
            return bx->primitive;
    }
    return ctx.vm.raise("TypeError", "String.prototype.toString requires a String receiver");
}

Value native_string_charAt(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double pos = int_of(ctx, ctx.arg(0));
    if (pos < 0 || pos >= static_cast<double>(u.size())) return ctx.vm.str("");
    return from_u16(ctx, std::u16string_view(u).substr(static_cast<size_t>(pos), 1));
}

Value native_string_charCodeAt(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double pos = int_of(ctx, ctx.arg(0));
    if (pos < 0 || pos >= static_cast<double>(u.size()))
        return Value(std::numeric_limits<double>::quiet_NaN());
    return Value(static_cast<double>(u[static_cast<size_t>(pos)]));
}

Value native_string_codePointAt(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double pos = int_of(ctx, ctx.arg(0));
    if (pos < 0 || pos >= static_cast<double>(u.size())) return {};
    const size_t i = static_cast<size_t>(pos);
    uint32_t cp = u[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (u[i + 1] - 0xDC00);
    }
    return Value(static_cast<double>(cp));
}

Value native_string_at(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double rel = int_of(ctx, ctx.arg(0));
    const int64_t idx = rel < 0 ? static_cast<int64_t>(u.size()) + static_cast<int64_t>(rel)
                                : static_cast<int64_t>(rel);
    if (idx < 0 || idx >= static_cast<int64_t>(u.size())) return {};
    return from_u16(ctx, std::u16string_view(u).substr(static_cast<size_t>(idx), 1));
}

Value native_string_slice(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const size_t len = u.size();
    const size_t s = rel_idx(ctx.arg(0).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(0)), len);
    const size_t e = rel_idx(ctx.arg(1).is_undefined() ? static_cast<double>(len) : int_of(ctx, ctx.arg(1)), len);
    if (s >= e) return ctx.vm.str("");
    return from_u16(ctx, std::u16string_view(u).substr(s, e - s));
}

Value native_string_substring(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const size_t len = u.size();
    size_t s = clamp_idx(ctx.arg(0).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(0)), len);
    size_t e = clamp_idx(ctx.arg(1).is_undefined() ? static_cast<double>(len) : int_of(ctx, ctx.arg(1)), len);
    if (s > e) std::swap(s, e);
    return from_u16(ctx, std::u16string_view(u).substr(s, e - s));
}

Value native_string_substr(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const size_t len = u.size();
    const double raw_s = ctx.arg(0).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(0));
    const size_t s = raw_s < 0 ? rel_idx(raw_s, len) : clamp_idx(raw_s, len);
    const size_t cnt = ctx.arg(1).is_undefined() ? (len - s) : clamp_idx(int_of(ctx, ctx.arg(1)), len - s);
    return from_u16(ctx, std::u16string_view(u).substr(s, std::min(cnt, len - s)));
}

Value native_string_indexOf(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const std::u16string needle = utf8_to_u16(str_of(ctx, ctx.arg(0)));
    const size_t len = u.size();
    const bool last = ctx.callee->class_name == "lastIndexOf";
    if (last) {
        const double pos = ctx.arg(1).is_undefined() ? std::numeric_limits<double>::infinity()
                                                     : num_of(ctx, ctx.arg(1));
        const size_t start = std::isnan(pos) ? 0 : clamp_idx(pos, len);
        const auto found = u.rfind(needle, start);
        return Value(found == std::u16string::npos ? -1.0 : static_cast<double>(found));
    }
    const size_t pos = clamp_idx(ctx.arg(1).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(1)), len);
    const auto found = u.find(needle, pos);
    return Value(found == std::u16string::npos ? -1.0 : static_cast<double>(found));
}

Value native_string_includes(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const std::u16string needle = utf8_to_u16(str_of(ctx, ctx.arg(0)));
    const size_t pos = clamp_idx(ctx.arg(1).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(1)), u.size());
    return Value(u.find(needle, pos) != std::u16string::npos);
}

Value native_string_startsWith(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const std::u16string needle = utf8_to_u16(str_of(ctx, ctx.arg(0)));
    const size_t pos = clamp_idx(ctx.arg(1).is_undefined() ? 0.0 : int_of(ctx, ctx.arg(1)), u.size());
    return Value(pos + needle.size() <= u.size() &&
                 std::u16string_view(u).substr(pos, needle.size()) == needle);
}

Value native_string_endsWith(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const std::u16string needle = utf8_to_u16(str_of(ctx, ctx.arg(0)));
    const size_t end = clamp_idx(ctx.arg(1).is_undefined() ? static_cast<double>(u.size()) : int_of(ctx, ctx.arg(1)), u.size());
    return Value(needle.size() <= end && std::u16string_view(u).substr(end - needle.size(), needle.size()) == needle);
}

Value native_string_trim(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    auto is_ws = [](char16_t c) {
        return c == u' ' || (c >= u'\t' && c <= u'\r') || c == 0xA0 || c == 0xFEFF || c == 0x2028 ||
               c == 0x2029 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F ||
               c == 0x3000 || c == 0x1680;
    };
    const std::string_view mode = ctx.callee->class_name;
    size_t s = 0, e = u.size();
    if (mode != "trimEnd") while (s < e && is_ws(u[s])) ++s;
    if (mode != "trimStart") while (e > s && is_ws(u[e - 1])) --e;
    return from_u16(ctx, std::u16string_view(u).substr(s, e - s));
}

Value native_string_case(CallContext& ctx) {
    std::u16string u = this_u16(ctx);
    const bool upper = ctx.callee->class_name == "toUpperCase";
    for (auto& c : u) {
        if (upper) {
            if (c >= u'a' && c <= u'z') c = static_cast<char16_t>(c - 32);
            else if (c >= 0xE0 && c <= 0xFE && c != 0xF7) c = static_cast<char16_t>(c - 32);
        } else {
            if (c >= u'A' && c <= u'Z') c = static_cast<char16_t>(c + 32);
            else if (c >= 0xC0 && c <= 0xDE && c != 0xD7) c = static_cast<char16_t>(c + 32);
        }
    }
    return from_u16(ctx, u);
}

Value native_string_repeat(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double n = int_of(ctx, ctx.arg(0));
    if (n < 0 || std::isinf(n)) return ctx.vm.raise("RangeError", "Invalid count value");
    const size_t cnt = static_cast<size_t>(std::min(n, 1e7));
    if (u.size() * cnt > ctx.vm.limits().max_string_bytes * 2)
        return ctx.vm.raise("RangeError", "Invalid string length");
    std::u16string out;
    out.reserve(u.size() * cnt);
    for (size_t i = 0; i < cnt; ++i) out += u;
    return from_u16(ctx, out);
}

Value native_string_pad(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    const double target = int_of(ctx, ctx.arg(0));
    if (target <= static_cast<double>(u.size())) return from_u16(ctx, u);
    const size_t total = static_cast<size_t>(std::min(target, 1e7));
    const std::u16string fill = ctx.arg(1).is_undefined() ? std::u16string(u" ")
                                                         : utf8_to_u16(str_of(ctx, ctx.arg(1)));
    if (fill.empty()) return from_u16(ctx, u);
    const size_t pad_len = total - u.size();
    std::u16string pad;
    pad.reserve(pad_len);
    while (pad.size() < pad_len) {
        const size_t take = std::min(pad_len - pad.size(), fill.size());
        pad.append(fill, 0, take);
    }
    if (ctx.callee->class_name == "padStart") return from_u16(ctx, pad + u);
    return from_u16(ctx, u + pad);
}

Value native_string_concat(CallContext& ctx) {
    std::string out = u16_to_utf8(this_u16(ctx));
    for (const Value& a : ctx.args) out += str_of(ctx, a);
    return ctx.vm.str_owned(std::move(out));
}

// RegExp helpers shared with String methods.
struct RegExpView {
    Object* obj = nullptr;
    RegExpData* data = nullptr;
    bool global = false;
    bool sticky = false;
};

RegExpView as_regexp(Value v) {
    if (v.is_object()) {
        if (auto* rd = v.as_object()->as_regexp()) {
            return RegExpView{v.as_object(), rd, rd->flags.find('g') != std::string::npos,
                              rd->flags.find('y') != std::string::npos};
        }
    }
    return {};
}

RegexMatch exec_regexp(CallContext& ctx, const RegExpView& re, std::string_view input) {
    size_t start = 0;
    if (re.global || re.sticky) {
        Completion c;
        Value li = ctx.vm.get_prop(Value(re.obj), "lastIndex", c);
        const double d = int_of(ctx, li);
        start = d < 0 ? 0 : static_cast<size_t>(std::min(d, 1e9));
    }
    RegexMatch m = regexp_exec(re.data->compiled.get(), re.data->pattern, re.data->flags, input, start);
    if (re.global || re.sticky) {
        Completion c;
        ctx.vm.set_prop(Value(re.obj), "lastIndex",
                        Value(m.matched ? static_cast<double>(m.end) : 0.0), true, c);
    }
    return m;
}

std::u16string expand_replacement(std::u16string_view rep, std::u16string_view input,
                                  size_t m_start, size_t m_end,
                                  const std::vector<std::optional<std::u16string>>& caps) {
    std::u16string out;
    for (size_t i = 0; i < rep.size(); ++i) {
        if (rep[i] != u'$' || i + 1 >= rep.size()) {
            out.push_back(rep[i]);
            continue;
        }
        const char16_t nx = rep[i + 1];
        if (nx == u'$') { out.push_back(u'$'); ++i; }
        else if (nx == u'&') { out.append(input.substr(m_start, m_end - m_start)); ++i; }
        else if (nx == u'`') { out.append(input.substr(0, m_start)); ++i; }
        else if (nx == u'\'') { out.append(input.substr(m_end)); ++i; }
        else if (nx >= u'0' && nx <= u'9') {
            size_t num = static_cast<size_t>(nx - u'0');
            size_t consumed = 1;
            if (i + 2 < rep.size() && rep[i + 2] >= u'0' && rep[i + 2] <= u'9') {
                const size_t two = num * 10 + static_cast<size_t>(rep[i + 2] - u'0');
                if (two > 0 && two < caps.size()) {
                    num = two;
                    consumed = 2;
                }
            }
            if (num > 0 && num < caps.size()) {
                if (caps[num]) out += *caps[num];
                i += consumed;
            } else {
                out.push_back(u'$');
            }
        } else {
            out.push_back(u'$');
        }
    }
    return out;
}

Value native_string_replace(CallContext& ctx) {
    const bool all = ctx.callee->class_name == "replaceAll";
    const std::u16string input = this_u16(ctx);
    const std::string input_utf8 = u16_to_utf8(input);
    const Value pat = ctx.arg(0);
    const Value rep = ctx.arg(1);
    const bool rep_fn = rep.is_object() && rep.as_object()->callable();

    struct Piece {
        size_t start = 0, end = 0;
        std::vector<std::optional<std::u16string>> caps;
    };
    std::vector<Piece> matches;
    if (RegExpView re = as_regexp(pat); re.obj) {
        if (all && !re.global) return ctx.vm.raise("TypeError", "replaceAll requires a global RegExp");
        if (re.global) {
            Completion c;
            ctx.vm.set_prop(Value(re.obj), "lastIndex", Value(0.0), true, c);
        }
        const bool loop_all = all || re.global;
        size_t search_from = 0;
        while (search_from <= input.size()) {
            if (!ctx.vm.consume_step()) return {};
            RegexMatch m = loop_all
                               ? regexp_exec(re.data->compiled.get(), re.data->pattern, re.data->flags,
                                             input_utf8, search_from)
                               : exec_regexp(ctx, re, input_utf8);
            if (!m.matched) break;
            Piece p;
            p.start = m.start;
            p.end = m.end;
            p.caps = std::move(m.captures);
            matches.push_back(std::move(p));
            if (!loop_all) break;
            search_from = m.end > m.start ? m.end : m.end + 1;
        }
    } else {
        const std::u16string needle = utf8_to_u16(str_of(ctx, pat));
        size_t pos = 0;
        while (pos <= input.size()) {
            const size_t found = input.find(needle, pos);
            if (found == std::u16string::npos) break;
            Piece p;
            p.start = found;
            p.end = found + needle.size();
            p.caps = {std::u16string(needle)};
            matches.push_back(std::move(p));
            if (!all) break;
            pos = needle.empty() ? found + 1 : p.end;
        }
    }
    if (matches.empty()) return from_u16(ctx, input);
    std::u16string rep_u;
    if (!rep_fn) rep_u = utf8_to_u16(str_of(ctx, rep));
    std::u16string out;
    size_t cursor = 0;
    for (const auto& m : matches) {
        out.append(input, cursor, m.start - cursor);
        if (rep_fn) {
            std::vector<Value> args;
            args.push_back(from_u16(ctx, std::u16string_view(input).substr(m.start, m.end - m.start)));
            for (size_t g = 1; g < m.caps.size(); ++g)
                args.push_back(m.caps[g] ? from_u16(ctx, *m.caps[g]) : Value());
            args.push_back(Value(static_cast<double>(m.start)));
            args.push_back(from_u16(ctx, input));
            Completion c;
            Value r = ctx.vm.call(rep, {}, args, c);
            if (c.kind == CompletionKind::kThrow) return ctx.vm.rethrow(c);
            out += utf8_to_u16(str_of(ctx, r));
        } else {
            out += expand_replacement(rep_u, input, m.start, m.end, m.caps);
        }
        cursor = m.end;
    }
    out.append(input, cursor, input.size() - cursor);
    return from_u16(ctx, out);
}

Value native_string_split(CallContext& ctx) {
    if (ctx.this_val.is_nullish()) return ctx.vm.raise("TypeError", "String.prototype.split on null/undefined");
    const std::u16string input = this_u16(ctx);
    const std::string input_utf8 = u16_to_utf8(input);
    Completion c;
    const uint32_t limit = ctx.arg(1).is_undefined() ? 0xFFFFFFFFu : ctx.vm.to_uint32(ctx.arg(1), c);
    const size_t lim = std::min<size_t>(limit, ctx.vm.limits().max_array_length);
    std::vector<Value> out;
    if (lim == 0) return Value(ctx.vm.new_array({}));
    if (ctx.arg(0).is_undefined()) {
        out.push_back(from_u16(ctx, input));
        return Value(ctx.vm.new_array(std::move(out)));
    }
    if (RegExpView re = as_regexp(ctx.arg(0)); re.obj) {
        size_t last = 0, search = 0;
        while (search <= input.size() && out.size() < lim) {
            if (!ctx.vm.consume_step()) return {};
            RegexMatch m = regexp_exec(re.data->compiled.get(), re.data->pattern, re.data->flags,
                                       input_utf8, search);
            if (!m.matched || m.start == input.size()) break;
            if (m.start == m.end && m.start == last) {
                ++search;
                continue;
            }
            out.push_back(from_u16(ctx, std::u16string_view(input).substr(last, m.start - last)));
            for (size_t g = 1; g < m.captures.size() && out.size() < lim; ++g)
                out.push_back(m.captures[g] ? from_u16(ctx, *m.captures[g]) : Value());
            last = m.end;
            search = m.end > m.start ? m.end : m.end + 1;
        }
        if (out.size() < lim)
            out.push_back(from_u16(ctx, std::u16string_view(input).substr(last)));
        return Value(ctx.vm.new_array(std::move(out)));
    }
    const std::u16string sep = utf8_to_u16(str_of(ctx, ctx.arg(0)));
    if (sep.empty()) {
        for (size_t i = 0; i < input.size() && i < lim; ++i)
            out.push_back(from_u16(ctx, std::u16string_view(input).substr(i, 1)));
        return Value(ctx.vm.new_array(std::move(out)));
    }
    size_t pos = 0;
    while (out.size() < lim) {
        const size_t found = input.find(sep, pos);
        if (found == std::u16string::npos) break;
        out.push_back(from_u16(ctx, std::u16string_view(input).substr(pos, found - pos)));
        pos = found + sep.size();
    }
    if (out.size() < lim) out.push_back(from_u16(ctx, std::u16string_view(input).substr(pos)));
    return Value(ctx.vm.new_array(std::move(out)));
}

Object* make_match_array(CallContext& ctx, const RegexMatch& m) {
    std::vector<Value> vals;
    for (const auto& cp : m.captures) vals.push_back(cp ? from_u16(ctx, *cp) : Value());
    Object* arr = ctx.vm.new_array(std::move(vals));
    ctx.vm.define_own(arr, "index", Property{Value(static_cast<double>(m.start))});
    return arr;
}

Value native_string_match(CallContext& ctx) {
    const std::u16string input = this_u16(ctx);
    const std::string input_utf8 = u16_to_utf8(input);
    RegExpView re = as_regexp(ctx.arg(0));
    Object* owned = nullptr;
    if (!re.obj) {
        std::string err;
        const std::string pat = ctx.arg(0).is_undefined() ? "" : str_of(ctx, ctx.arg(0));
        auto cr = compile_regexp(pat, "", err);
        if (!cr) return ctx.vm.raise("SyntaxError", err);
        owned = ctx.vm.new_object(ctx.vm.builtins.regexp_proto, ObjKind::kRegExp);
        owned->data = RegExpData{pat, "", std::move(cr)};
        re = as_regexp(Value(owned));
    }
    if (re.global) {
        std::vector<Value> all;
        size_t pos = 0;
        while (pos <= input.size()) {
            RegexMatch m = regexp_exec(re.data->compiled.get(), re.data->pattern, re.data->flags,
                                       input_utf8, pos);
            if (!m.matched) break;
            all.push_back(from_u16(ctx, std::u16string_view(input).substr(m.start, m.end - m.start)));
            pos = m.end > m.start ? m.end : m.end + 1;
        }
        Completion c;
        ctx.vm.set_prop(Value(re.obj), "lastIndex", Value(0.0), true, c);
        if (all.empty()) return Value(nullptr);
        return Value(ctx.vm.new_array(std::move(all)));
    }
    RegexMatch m = exec_regexp(ctx, re, input_utf8);
    if (!m.matched) return Value(nullptr);
    Object* arr = make_match_array(ctx, m);
    ctx.vm.define_own(arr, "input", Property{from_u16(ctx, input)});
    return Value(arr);
}

Value native_string_search(CallContext& ctx) {
    const std::u16string input = this_u16(ctx);
    const std::string input_utf8 = u16_to_utf8(input);
    RegExpView re = as_regexp(ctx.arg(0));
    std::shared_ptr<void> owned;
    std::string pat, flags;
    if (!re.obj) {
        std::string err;
        pat = ctx.arg(0).is_undefined() ? "" : str_of(ctx, ctx.arg(0));
        owned = compile_regexp(pat, "", err);
        if (!owned) return ctx.vm.raise("SyntaxError", err);
    }
    RegexMatch m = re.obj ? regexp_exec(re.data->compiled.get(), re.data->pattern, re.data->flags, input_utf8, 0)
                          : regexp_exec(owned.get(), pat, "", input_utf8, 0);
    return Value(m.matched ? static_cast<double>(m.start) : -1.0);
}

Value native_string_iterator(CallContext& ctx) {
    const std::u16string u = this_u16(ctx);
    std::vector<Value> cps;
    for (size_t i = 0; i < u.size(); ++i) {
        size_t len = 1;
        if (u[i] >= 0xD800 && u[i] <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF)
            len = 2;
        cps.push_back(from_u16(ctx, std::u16string_view(u).substr(i, len)));
        i += len - 1;
    }
    return Value(ctx.vm.make_array_iterator(std::move(cps), 0));
}

// ---- RegExp ----

Value native_regexp_ctor(CallContext& ctx) {
    std::string pat, flags;
    if (RegExpView re = as_regexp(ctx.arg(0)); re.obj && ctx.arg(1).is_undefined()) {
        pat = re.data->pattern;
        flags = re.data->flags;
    } else {
        pat = ctx.arg(0).is_undefined() ? "" : str_of(ctx, ctx.arg(0));
        flags = ctx.arg(1).is_undefined() ? "" : str_of(ctx, ctx.arg(1));
    }
    std::string err;
    auto cr = compile_regexp(pat, flags, err);
    if (!cr) return ctx.vm.raise("SyntaxError", "Invalid regular expression: " + err);
    Object* o = ctx.vm.new_object(ctx.vm.builtins.regexp_proto, ObjKind::kRegExp);
    o->class_name = "RegExp";
    o->data = RegExpData{pat, flags, std::move(cr)};
    ctx.vm.define_own(o, "lastIndex", Property{Value(0.0), nullptr, nullptr, kWritable, false});
    return Value(o);
}

Value native_regexp_exec(CallContext& ctx) {
    RegExpView re = as_regexp(ctx.this_val);
    if (!re.obj) return ctx.vm.raise("TypeError", "RegExp.prototype.exec called on non-RegExp");
    const std::string s = str_of(ctx, ctx.arg(0));
    RegexMatch m = exec_regexp(ctx, re, s);
    if (!m.matched) return Value(nullptr);
    Object* arr = make_match_array(ctx, m);
    ctx.vm.define_own(arr, "input", Property{ctx.vm.str_owned(s)});
    return Value(arr);
}

Value native_regexp_test(CallContext& ctx) {
    RegExpView re = as_regexp(ctx.this_val);
    if (!re.obj) return ctx.vm.raise("TypeError", "RegExp.prototype.test called on non-RegExp");
    const std::string s = str_of(ctx, ctx.arg(0));
    return Value(exec_regexp(ctx, re, s).matched);
}

Value native_regexp_toString(CallContext& ctx) {
    RegExpView re = as_regexp(ctx.this_val);
    if (!re.obj) return ctx.vm.raise("TypeError", "RegExp.prototype.toString called on non-RegExp");
    const std::string_view src =
        re.data->pattern.empty() ? std::string_view("(?:)") : std::string_view(re.data->pattern);
    std::string out;
    out.reserve(src.size() + re.data->flags.size() + 2);
    out.push_back('/');
    out.append(src);
    out.push_back('/');
    out.append(re.data->flags);
    return ctx.vm.str_owned(std::move(out));
}

Value native_regexp_flag_getter(CallContext& ctx) {
    RegExpView re = as_regexp(ctx.this_val);
    if (!re.obj) return ctx.vm.raise("TypeError", "RegExp getter called on non-RegExp");
    const std::string& name = ctx.callee->class_name;
    if (name == "source") return ctx.vm.str_owned(re.data->pattern.empty() ? "(?:)" : re.data->pattern);
    if (name == "flags") return ctx.vm.str(re.data->flags);
    const char f = name == "global" ? 'g' : name == "ignoreCase" ? 'i' : name == "multiline" ? 'm' : 'y';
    return Value(re.data->flags.find(f) != std::string::npos);
}

// ---- Number & Boolean ----

Value native_number_ctor(CallContext& ctx) {
    const double d = ctx.args.empty() ? 0.0 : num_of(ctx, ctx.arg(0));
    if (!ctx.new_target.is_undefined()) {
        Object* o = ctx.vm.new_object(ctx.vm.builtins.number_proto, ObjKind::kBoxedPrimitive);
        o->class_name = "Number";
        o->data = BoxedData{Value(d)};
        return Value(o);
    }
    return Value(d);
}

double unbox_number(CallContext& ctx, bool& ok) {
    ok = true;
    if (ctx.this_val.is_number()) return ctx.this_val.as_number();
    if (ctx.this_val.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&ctx.this_val.as_object()->data);
            bx && bx->primitive.is_number())
            return bx->primitive.as_number();
    }
    ok = false;
    ctx.vm.raise("TypeError", "Number method called on incompatible receiver");
    return 0.0;
}

Value native_number_valueOf(CallContext& ctx) {
    bool ok = false;
    const double d = unbox_number(ctx, ok);
    return ok ? Value(d) : Value();
}

Value native_number_toString(CallContext& ctx) {
    bool ok = false;
    double d = unbox_number(ctx, ok);
    if (!ok) return {};
    const int radix = ctx.arg(0).is_undefined() ? 10 : static_cast<int>(int_of(ctx, ctx.arg(0)));
    if (radix == 10) return ctx.vm.str_owned(number_to_string(d));
    if (radix < 2 || radix > 36) return ctx.vm.raise("RangeError", "toString() radix must be between 2 and 36");
    if (!std::isfinite(d)) return ctx.vm.str_owned(number_to_string(d));
    if (d == 0.0) return ctx.vm.str("0");
    std::string sign;
    if (d < 0) { sign = "-"; d = -d; }
    double ip = std::floor(d);
    double fp = d - ip;
    static constexpr char kDig[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string whole;
    while (ip >= 1.0 && whole.size() < 1100) {
        const double q = std::floor(ip / radix);
        const int rem = static_cast<int>(ip - q * radix);
        whole.push_back(kDig[rem]);
        ip = q;
    }
    std::reverse(whole.begin(), whole.end());
    if (whole.empty()) whole = "0";
    if (fp > 0.0) {
        whole.push_back('.');
        for (int i = 0; i < 52 && fp > 0.0; ++i) {
            fp *= radix;
            const int digit = static_cast<int>(std::floor(fp));
            whole.push_back(kDig[digit]);
            fp -= digit;
        }
    }
    return ctx.vm.str_owned(sign + whole);
}

Value native_number_toFixed(CallContext& ctx) {
    bool ok = false;
    const double d = unbox_number(ctx, ok);
    if (!ok) return {};
    const int digits = ctx.arg(0).is_undefined() ? 0 : static_cast<int>(int_of(ctx, ctx.arg(0)));
    if (digits < 0 || digits > 100) return ctx.vm.raise("RangeError", "toFixed() digits argument must be between 0 and 100");
    if (!std::isfinite(d)) return ctx.vm.str_owned(number_to_string(d));
    if (std::abs(d) >= 1e21) return ctx.vm.str_owned(number_to_string(d));
    std::vector<char> buf(static_cast<size_t>(digits) + 400);
    std::snprintf(buf.data(), buf.size(), "%.*f", digits, d);
    std::string out(buf.data());
    // JS preserves sign of small negative numbers: (-0.001).toFixed(2) === "-0.00"
    if (d < 0 && out[0] != '-') out.insert(out.begin(), '-');
    if (d == 0.0) {
        std::snprintf(buf.data(), buf.size(), "%.*f", digits, 0.0);
        out = buf.data();
    }
    return ctx.vm.str_owned(std::move(out));
}

Value native_number_toPrecision(CallContext& ctx) {
    bool ok = false;
    const double d = unbox_number(ctx, ok);
    if (!ok) return {};
    if (ctx.arg(0).is_undefined()) return ctx.vm.str_owned(number_to_string(d));
    const int p = static_cast<int>(int_of(ctx, ctx.arg(0)));
    if (p < 1 || p > 100) return ctx.vm.raise("RangeError", "toPrecision() argument must be between 1 and 100");
    if (!std::isfinite(d)) return ctx.vm.str_owned(number_to_string(d));
    std::vector<char> buf(static_cast<size_t>(p) + 400);
    std::snprintf(buf.data(), buf.size(), "%.*g", p, d);
    return ctx.vm.str_owned(buf.data());
}

Value native_number_isInteger(CallContext& ctx) {
    const Value& v = ctx.arg(0);
    if (!v.is_number() || !std::isfinite(v.as_number())) return Value(false);
    return Value(std::trunc(v.as_number()) == v.as_number());
}

Value native_number_isSafeInteger(CallContext& ctx) {
    const Value& v = ctx.arg(0);
    if (!v.is_number() || !std::isfinite(v.as_number()) || std::trunc(v.as_number()) != v.as_number())
        return Value(false);
    return Value(std::abs(v.as_number()) <= 9007199254740991.0);
}

Value native_number_isNaN(CallContext& ctx) {
    return Value(ctx.arg(0).is_number() && std::isnan(ctx.arg(0).as_number()));
}

Value native_number_isFinite(CallContext& ctx) {
    return Value(ctx.arg(0).is_number() && std::isfinite(ctx.arg(0).as_number()));
}

Value native_boolean_ctor(CallContext& ctx) {
    const bool b = ctx.vm.to_boolean(ctx.arg(0));
    if (!ctx.new_target.is_undefined()) {
        Object* o = ctx.vm.new_object(ctx.vm.builtins.boolean_proto, ObjKind::kBoxedPrimitive);
        o->class_name = "Boolean";
        o->data = BoxedData{Value(b)};
        return Value(o);
    }
    return Value(b);
}

Value native_boolean_valueOf(CallContext& ctx) {
    if (ctx.this_val.is_bool()) return ctx.this_val;
    if (ctx.this_val.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&ctx.this_val.as_object()->data);
            bx && bx->primitive.is_bool())
            return bx->primitive;
    }
    return ctx.vm.raise("TypeError", "Boolean.prototype.valueOf requires a Boolean");
}

Value native_boolean_toString(CallContext& ctx) {
    Value b = native_boolean_valueOf(ctx);
    return b.is_bool() ? ctx.vm.str(b.as_bool() ? "true" : "false") : Value();
}

// ---- Math ----

Value native_math_unary(CallContext& ctx) {
    const double x = num_of(ctx, ctx.arg(0));
    const std::string& op = ctx.callee->class_name;
    if (op == "abs") return Value(std::abs(x));
    if (op == "floor") return Value(std::floor(x));
    if (op == "ceil") return Value(std::ceil(x));
    if (op == "trunc") return Value(std::trunc(x));
    if (op == "sqrt") return Value(std::sqrt(x));
    if (op == "cbrt") return Value(std::cbrt(x));
    if (op == "sin") return Value(std::sin(x));
    if (op == "cos") return Value(std::cos(x));
    if (op == "tan") return Value(std::tan(x));
    if (op == "asin") return Value(std::asin(x));
    if (op == "acos") return Value(std::acos(x));
    if (op == "atan") return Value(std::atan(x));
    if (op == "exp") return Value(std::exp(x));
    if (op == "log") return Value(std::log(x));
    if (op == "log2") return Value(std::log2(x));
    if (op == "log10") return Value(std::log10(x));
    if (op == "sign") {
        if (std::isnan(x) || x == 0.0) return Value(x);
        return Value(x > 0 ? 1.0 : -1.0);
    }
    if (op == "round") {
        if (!std::isfinite(x) || x == 0.0) return Value(x);
        const double r = std::floor(x + 0.5);
        if (r == 0.0 && x < 0.0) return Value(-0.0);
        return Value(r);
    }
    return Value(std::numeric_limits<double>::quiet_NaN());
}

Value native_math_minmax(CallContext& ctx) {
    const bool is_min = ctx.callee->class_name == "min";
    double best = is_min ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
    for (const Value& a : ctx.args) {
        const double x = num_of(ctx, a);
        if (std::isnan(x)) return Value(x);
        if (is_min ? (x < best || (x == 0.0 && best == 0.0 && std::signbit(x)))
                   : (x > best || (x == 0.0 && best == 0.0 && !std::signbit(x))))
            best = x;
    }
    return Value(best);
}

Value native_math_pow(CallContext& ctx) {
    return Value(std::pow(num_of(ctx, ctx.arg(0)), num_of(ctx, ctx.arg(1))));
}

Value native_math_atan2(CallContext& ctx) {
    return Value(std::atan2(num_of(ctx, ctx.arg(0)), num_of(ctx, ctx.arg(1))));
}

Value native_math_hypot(CallContext& ctx) {
    double sum = 0.0;
    for (const Value& a : ctx.args) {
        const double x = std::abs(num_of(ctx, a));
        if (std::isinf(x)) return Value(x);
        sum = std::hypot(sum, x);
    }
    return Value(sum);
}

Value native_math_random(CallContext& ctx) { return Value(ctx.vm.next_random()); }

// ---- JSON ----

struct JsonParser {
    Vm& vm;
    std::string_view s;
    size_t pos = 0;
    int depth = 0;
    std::string error;

    void ws() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }
    bool eat(char c) {
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }
    Value parse() {
        ws();
        Value v = value();
        ws();
        if (error.empty() && pos != s.size()) error = "Unexpected non-whitespace character after JSON";
        return v;
    }
    Value value() {
        if (++depth > 256) { error = "JSON nesting too deep"; return {}; }
        ws();
        if (pos >= s.size()) { error = "Unexpected end of JSON input"; --depth; return {}; }
        const char c = s[pos];
        Value out;
        if (c == '"') out = vm.str_owned(string_lit());
        else if (c == '{') out = Value(object());
        else if (c == '[') out = Value(array());
        else if (s.substr(pos, 4) == "true") { pos += 4; out = Value(true); }
        else if (s.substr(pos, 5) == "false") { pos += 5; out = Value(false); }
        else if (s.substr(pos, 4) == "null") { pos += 4; out = Value(nullptr); }
        else if (c == '-' || (c >= '0' && c <= '9')) out = Value(number());
        else error = "Unexpected token in JSON at position " + std::to_string(pos);
        --depth;
        return out;
    }
    std::string string_lit() {
        if (!eat('"')) { error = "Expected '\"'"; return {}; }
        std::u16string u;
        while (pos < s.size()) {
            const char c = s[pos++];
            if (c == '"') return u16_to_utf8(u);
            if (static_cast<unsigned char>(c) < 0x20) { error = "Bad control character in string literal"; return {}; }
            if (c != '\\') {
                // Collect raw UTF-8 run.
                u += utf8_to_u16(std::string_view(&c, 1));
                continue;
            }
            if (pos >= s.size()) break;
            const char e = s[pos++];
            switch (e) {
                case '"': u.push_back(u'"'); break;
                case '\\': u.push_back(u'\\'); break;
                case '/': u.push_back(u'/'); break;
                case 'b': u.push_back(u'\b'); break;
                case 'f': u.push_back(u'\f'); break;
                case 'n': u.push_back(u'\n'); break;
                case 'r': u.push_back(u'\r'); break;
                case 't': u.push_back(u'\t'); break;
                case 'u': {
                    if (pos + 4 > s.size()) { error = "Bad Unicode escape"; return {}; }
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int hv = util::hex_value(s[pos++]);
                        if (hv < 0) { error = "Bad Unicode escape"; return {}; }
                        cp = cp * 16 + static_cast<uint32_t>(hv);
                    }
                    u.push_back(static_cast<char16_t>(cp));
                    break;
                }
                default: error = "Bad escaped character in JSON"; return {};
            }
        }
        error = "Unterminated string in JSON";
        return {};
    }
    double number() {
        const size_t start = pos;
        eat('-');
        if (eat('0')) {
        } else {
            if (pos >= s.size() || !util::is_ascii_digit(s[pos])) { error = "Invalid number"; return 0; }
            while (pos < s.size() && util::is_ascii_digit(s[pos])) ++pos;
        }
        if (eat('.')) {
            if (pos >= s.size() || !util::is_ascii_digit(s[pos])) { error = "Invalid fraction"; return 0; }
            while (pos < s.size() && util::is_ascii_digit(s[pos])) ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || !util::is_ascii_digit(s[pos])) { error = "Invalid exponent"; return 0; }
            while (pos < s.size() && util::is_ascii_digit(s[pos])) ++pos;
        }
        return std::strtod(std::string(s.substr(start, pos - start)).c_str(), nullptr);
    }
    Object* object() {
        eat('{');
        Object* o = vm.new_object(vm.builtins.object_proto);
        ws();
        if (eat('}')) return o;
        while (error.empty()) {
            ws();
            std::string k = string_lit();
            if (!error.empty()) return o;
            ws();
            if (!eat(':')) { error = "Expected ':'"; return o; }
            Value v = value();
            if (!error.empty()) return o;
            vm.define_own(o, std::move(k), Property{v});
            ws();
            if (eat('}')) return o;
            if (!eat(',')) { error = "Expected ',' or '}'"; return o; }
        }
        return o;
    }
    Object* array() {
        eat('[');
        Object* a = vm.new_array();
        ws();
        if (eat(']')) return a;
        while (error.empty()) {
            Value v = value();
            if (!error.empty()) return a;
            a->as_array()->elems.push_back(v);
            a->as_array()->present.push_back(true);
            ws();
            if (eat(']')) return a;
            if (!eat(',')) { error = "Expected ',' or ']'"; return a; }
        }
        return a;
    }
};

Value internalize_json(CallContext& ctx, Object* holder, const std::string& key, Value reviver) {
    Completion c;
    Value val = ctx.vm.get_prop(Value(holder), key, c);
    if (val.is_object()) {
        Object* o = val.as_object();
        if (o->as_array()) {
            const size_t len = o->as_array()->elems.size();
            for (size_t i = 0; i < len; ++i) {
                Value nv = internalize_json(ctx, o, std::to_string(i), reviver);
                if (nv.is_undefined()) ctx.vm.delete_prop(val, std::to_string(i), c);
                else ctx.vm.set_prop(val, std::to_string(i), nv, false, c);
            }
        } else {
            for (const auto& k : o->props.own_keys(true)) {
                Value nv = internalize_json(ctx, o, k, reviver);
                if (nv.is_undefined()) ctx.vm.delete_prop(val, k, c);
                else ctx.vm.set_prop(val, k, nv, false, c);
            }
        }
    }
    return ctx.vm.call(reviver, Value(holder), {ctx.vm.str(key), val}, c);
}

Value native_json_parse(CallContext& ctx) {
    const std::string text = str_of(ctx, ctx.arg(0));
    JsonParser jp{ctx.vm, text, 0, 0, {}};
    Value v = jp.parse();
    if (!jp.error.empty()) return ctx.vm.raise("SyntaxError", jp.error);
    if (ctx.arg(1).is_object() && ctx.arg(1).as_object()->callable()) {
        Object* root = ctx.vm.new_object(ctx.vm.builtins.object_proto);
        ctx.vm.define_own(root, "", Property{v});
        return internalize_json(ctx, root, "", ctx.arg(1));
    }
    return v;
}

void quote_json(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

bool stringify_value(CallContext& ctx, const std::string& key, Object* holder, Value replacer,
                     const std::vector<std::string>* prop_list, const std::string& gap,
                     std::vector<Object*>& stack, std::string& out) {
    Completion c;
    Value v = ctx.vm.get_prop(Value(holder), key, c);
    if (v.is_object()) {
        Value to_json = ctx.vm.get_prop(v, "toJSON", c);
        if (to_json.is_object() && to_json.as_object()->callable())
            v = ctx.vm.call(to_json, v, {ctx.vm.str(key)}, c);
    }
    if (replacer.is_object() && replacer.as_object()->callable())
        v = ctx.vm.call(replacer, Value(holder), {ctx.vm.str(key), v}, c);
    if (v.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&v.as_object()->data)) {
            if (bx->primitive.is_number()) v = Value(num_of(ctx, v));
            else if (bx->primitive.is_string() || bx->primitive.is_bool()) v = bx->primitive;
        }
    }
    if (v.is_null()) { out += "null"; return true; }
    if (v.is_bool()) { out += v.as_bool() ? "true" : "false"; return true; }
    if (v.is_number()) {
        out += std::isfinite(v.as_number()) ? number_to_string(v.as_number()) : "null";
        return true;
    }
    if (v.is_string()) {
        quote_json(out, v.u.string->utf8);
        return true;
    }
    if (!v.is_object() || v.as_object()->callable()) return false;

    Object* o = v.as_object();
    if (std::find(stack.begin(), stack.end(), o) != stack.end()) {
        ctx.vm.raise("TypeError", "Converting circular structure to JSON");
        return false;
    }
    if (stack.size() > 128) {
        ctx.vm.raise("RangeError", "JSON structure too deep");
        return false;
    }
    stack.push_back(o);
    const std::string indent(stack.size() * gap.size(), '\0');
    std::string step_indent;
    for (size_t i = 0; i < stack.size(); ++i) step_indent += gap;
    const std::string prev_indent = step_indent.substr(0, step_indent.size() - gap.size());
    (void)indent;

    if (auto* ad = o->as_array()) {
        out.push_back('[');
        for (size_t i = 0; i < ad->elems.size(); ++i) {
            if (i) out.push_back(',');
            if (!gap.empty()) out += "\n" + step_indent;
            std::string elem;
            if (!stringify_value(ctx, std::to_string(i), o, replacer, prop_list, gap, stack, elem))
                elem = "null";
            out += elem;
        }
        if (!ad->elems.empty() && !gap.empty()) out += "\n" + prev_indent;
        out.push_back(']');
    } else {
        out.push_back('{');
        std::vector<std::string> keys = prop_list ? *prop_list : o->props.own_keys(true);
        bool first = true;
        for (const auto& k : keys) {
            if (!k.empty() && k[0] == '\x01') continue;
            std::string piece;
            if (!stringify_value(ctx, k, o, replacer, prop_list, gap, stack, piece)) {
                if (ctx.vm.has_exception()) { stack.pop_back(); return false; }
                continue;
            }
            if (!first) out.push_back(',');
            first = false;
            if (!gap.empty()) out += "\n" + step_indent;
            quote_json(out, k);
            out += gap.empty() ? ":" : ": ";
            out += piece;
        }
        if (!first && !gap.empty()) out += "\n" + prev_indent;
        out.push_back('}');
    }
    stack.pop_back();
    return true;
}

Value native_json_stringify(CallContext& ctx) {
    std::string gap;
    Value sp = ctx.arg(2);
    if (sp.is_object()) {
        if (auto* bx = std::get_if<BoxedData>(&sp.as_object()->data)) sp = bx->primitive;
    }
    if (sp.is_number()) {
        const int n = std::clamp(static_cast<int>(int_of(ctx, sp)), 0, 10);
        gap.assign(static_cast<size_t>(std::max(0, n)), ' ');
    } else if (sp.is_string()) {
        const std::u16string u = utf8_to_u16(sp.u.string->utf8);
        gap = u16_to_utf8(std::u16string_view(u).substr(0, std::min<size_t>(10, u.size())));
    }
    Value replacer = ctx.arg(1);
    std::vector<std::string> plist;
    bool use_plist = false;
    if (replacer.is_object() && replacer.as_object()->as_array()) {
        use_plist = true;
        for (const Value& item : replacer.as_object()->as_array()->elems) {
            Value p = item;
            if (p.is_object()) {
                if (auto* bx = std::get_if<BoxedData>(&p.as_object()->data)) p = bx->primitive;
            }
            if (p.is_string() || p.is_number()) {
                std::string k = str_of(ctx, p);
                if (std::find(plist.begin(), plist.end(), k) == plist.end()) plist.push_back(k);
            }
        }
    }
    Object* root = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    ctx.vm.define_own(root, "", Property{ctx.arg(0)});
    std::vector<Object*> stack;
    std::string out;
    if (!stringify_value(ctx, "", root, replacer, use_plist ? &plist : nullptr, gap, stack, out))
        return {};
    return ctx.vm.str_owned(std::move(out));
}

}  // namespace

void install_builtins_part2(Vm& vm) {
    auto& b = vm.builtins;

    // String
    auto& sp = b.string_proto;
    vm.define_own(sp, "length", Property{Value(0.0), nullptr, nullptr, 0, false});
    vm.define_method(sp, "toString", native_string_toString, 0);
    vm.define_method(sp, "valueOf", native_string_toString, 0);
    vm.define_method(sp, "charAt", native_string_charAt, 1);
    vm.define_method(sp, "charCodeAt", native_string_charCodeAt, 1);
    vm.define_method(sp, "codePointAt", native_string_codePointAt, 1);
    vm.define_method(sp, "at", native_string_at, 1);
    vm.define_method(sp, "slice", native_string_slice, 2);
    vm.define_method(sp, "substring", native_string_substring, 2);
    vm.define_method(sp, "substr", native_string_substr, 2);
    vm.define_method(sp, "indexOf", native_string_indexOf, 1);
    Object* lio = vm.new_native("lastIndexOf", native_string_indexOf, 1);
    vm.define_own(sp, "lastIndexOf", Property{Value(lio), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(sp, "includes", native_string_includes, 1);
    vm.define_method(sp, "startsWith", native_string_startsWith, 1);
    vm.define_method(sp, "endsWith", native_string_endsWith, 1);
    for (const char* m : {"trim", "trimStart", "trimEnd"})
        vm.define_own(sp, m, Property{Value(vm.new_native(m, native_string_trim, 0)), nullptr, nullptr, kBuiltinAttrs, false});
    for (const char* m : {"toUpperCase", "toLowerCase"})
        vm.define_own(sp, m, Property{Value(vm.new_native(m, native_string_case, 0)), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(sp, "repeat", native_string_repeat, 1);
    for (const char* m : {"padStart", "padEnd"})
        vm.define_own(sp, m, Property{Value(vm.new_native(m, native_string_pad, 1)), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(sp, "concat", native_string_concat, 1);
    vm.define_method(sp, "replace", native_string_replace, 2);
    Object* ra = vm.new_native("replaceAll", native_string_replace, 2);
    vm.define_own(sp, "replaceAll", Property{Value(ra), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(sp, "split", native_string_split, 2);
    vm.define_method(sp, "match", native_string_match, 1);
    vm.define_method(sp, "search", native_string_search, 1);
    vm.define_own(sp, std::string(kSymIterator),
                  Property{Value(vm.new_native("[Symbol.iterator]", native_string_iterator, 0)),
                           nullptr, nullptr, kBuiltinAttrs, false});

    b.string_ctor = vm.new_native("String", native_string_ctor, 1, nullptr, true);
    vm.define_own(b.string_ctor, "prototype", Property{Value(sp), nullptr, nullptr, 0, false});
    vm.define_own(sp, "constructor", Property{Value(b.string_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.string_ctor, "fromCharCode", native_string_fromCharCode, 1);
    vm.define_method(b.string_ctor, "fromCodePoint", native_string_fromCodePoint, 1);
    vm.set_global("String", Value(b.string_ctor));

    // RegExp
    vm.define_method(b.regexp_proto, "exec", native_regexp_exec, 1);
    vm.define_method(b.regexp_proto, "test", native_regexp_test, 1);
    vm.define_method(b.regexp_proto, "toString", native_regexp_toString, 0);
    for (const char* g : {"source", "flags", "global", "ignoreCase", "multiline", "sticky"}) {
        Object* getter = vm.new_native(g, native_regexp_flag_getter, 0);
        b.regexp_proto->props.set(g, Property{{}, getter, nullptr, kConfigurable, true});
    }
    b.regexp_ctor = vm.new_native("RegExp", native_regexp_ctor, 2, nullptr, true);
    vm.define_own(b.regexp_ctor, "prototype", Property{Value(b.regexp_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.regexp_proto, "constructor", Property{Value(b.regexp_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.set_global("RegExp", Value(b.regexp_ctor));

    // Number
    auto& np = b.number_proto;
    vm.define_method(np, "valueOf", native_number_valueOf, 0);
    vm.define_method(np, "toString", native_number_toString, 1);
    vm.define_method(np, "toFixed", native_number_toFixed, 1);
    vm.define_method(np, "toPrecision", native_number_toPrecision, 1);
    Object* num_ctor = vm.new_native("Number", native_number_ctor, 1, nullptr, true);
    vm.define_own(num_ctor, "prototype", Property{Value(np), nullptr, nullptr, 0, false});
    vm.define_own(np, "constructor", Property{Value(num_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(num_ctor, "isInteger", native_number_isInteger, 1);
    vm.define_method(num_ctor, "isSafeInteger", native_number_isSafeInteger, 1);
    vm.define_method(num_ctor, "isNaN", native_number_isNaN, 1);
    vm.define_method(num_ctor, "isFinite", native_number_isFinite, 1);
    Completion c;
    vm.define_own(num_ctor, "parseInt", Property{vm.get_global("parseInt").value_or(Value()), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(num_ctor, "parseFloat", Property{vm.get_global("parseFloat").value_or(Value()), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(num_ctor, "EPSILON", Property{Value(std::numeric_limits<double>::epsilon()), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "MAX_SAFE_INTEGER", Property{Value(9007199254740991.0), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "MIN_SAFE_INTEGER", Property{Value(-9007199254740991.0), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "MAX_VALUE", Property{Value(std::numeric_limits<double>::max()), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "MIN_VALUE", Property{Value(std::numeric_limits<double>::denorm_min()), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "NaN", Property{Value(std::numeric_limits<double>::quiet_NaN()), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "POSITIVE_INFINITY", Property{Value(std::numeric_limits<double>::infinity()), nullptr, nullptr, 0, false});
    vm.define_own(num_ctor, "NEGATIVE_INFINITY", Property{Value(-std::numeric_limits<double>::infinity()), nullptr, nullptr, 0, false});
    vm.set_global("Number", Value(num_ctor));
    (void)c;

    // Boolean
    auto& bp = b.boolean_proto;
    vm.define_method(bp, "valueOf", native_boolean_valueOf, 0);
    vm.define_method(bp, "toString", native_boolean_toString, 0);
    Object* bool_ctor = vm.new_native("Boolean", native_boolean_ctor, 1, nullptr, true);
    vm.define_own(bool_ctor, "prototype", Property{Value(bp), nullptr, nullptr, 0, false});
    vm.define_own(bp, "constructor", Property{Value(bool_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.set_global("Boolean", Value(bool_ctor));

    // Math
    Object* math = vm.new_object(b.object_proto);
    math->class_name = "Math";
    vm.define_own(math, std::string(kSymToStringTag), Property{vm.str("Math"), nullptr, nullptr, kConfigurable, false});
    for (const auto& [k, v] : std::vector<std::pair<const char*, double>>{
             {"PI", 3.14159265358979323846}, {"E", 2.7182818284590452354},
             {"LN2", 0.69314718055994530942}, {"LN10", 2.30258509299404568402},
             {"LOG2E", 1.4426950408889634074}, {"LOG10E", 0.43429448190325182765},
             {"SQRT2", 1.4142135623730950488}, {"SQRT1_2", 0.7071067811865475244}}) {
        vm.define_own(math, k, Property{Value(v), nullptr, nullptr, 0, false});
    }
    for (const char* fn : {"abs", "floor", "ceil", "trunc", "round", "sqrt", "cbrt", "sign",
                           "sin", "cos", "tan", "asin", "acos", "atan", "exp", "log", "log2", "log10"})
        vm.define_own(math, fn, Property{Value(vm.new_native(fn, native_math_unary, 1)), nullptr, nullptr, kBuiltinAttrs, false});
    for (const char* fn : {"min", "max"})
        vm.define_own(math, fn, Property{Value(vm.new_native(fn, native_math_minmax, 2)), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(math, "pow", native_math_pow, 2);
    vm.define_method(math, "atan2", native_math_atan2, 2);
    vm.define_method(math, "hypot", native_math_hypot, 2);
    vm.define_method(math, "random", native_math_random, 0);
    vm.set_global("Math", Value(math));

    // JSON
    Object* json = vm.new_object(b.object_proto);
    json->class_name = "JSON";
    vm.define_own(json, std::string(kSymToStringTag), Property{vm.str("JSON"), nullptr, nullptr, kConfigurable, false});
    vm.define_method(json, "parse", native_json_parse, 2);
    vm.define_method(json, "stringify", native_json_stringify, 3);
    vm.set_global("JSON", Value(json));

    // Well-known symbols represented as non-enumerable internal keys.
    Object* sym = vm.new_native("Symbol", [](CallContext& cc) -> Value {
        if (!cc.new_target.is_undefined()) return cc.vm.raise("TypeError", "Symbol is not a constructor");
        static uint64_t next_sym = 1;
        const std::string desc = cc.arg(0).is_undefined() ? "" : str_of(cc, cc.arg(0));
        Object* o = cc.vm.new_object(cc.vm.builtins.object_proto, ObjKind::kBoxedPrimitive);
        o->class_name = "Symbol";
        o->data = BoxedData{cc.vm.str_owned("\x01sym#" + std::to_string(next_sym++) + ":" + desc)};
        return Value(o);
    }, 0);
    for (const auto& [name, key] : std::vector<std::pair<const char*, std::string_view>>{
             {"iterator", kSymIterator}, {"toPrimitive", kSymToPrimitive},
             {"hasInstance", kSymHasInstance}, {"toStringTag", kSymToStringTag}}) {
        Object* so = vm.new_object(vm.builtins.object_proto, ObjKind::kBoxedPrimitive);
        so->class_name = "Symbol";
        so->data = BoxedData{vm.str(key)};
        vm.define_own(sym, name, Property{Value(so), nullptr, nullptr, 0, false});
    }
    vm.set_global("Symbol", Value(sym));
}

}  // namespace toy::js

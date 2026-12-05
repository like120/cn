#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "toy/js/vm.hpp"
#include "toy/util/string.hpp"

namespace toy::js {

void install_builtins_part2(Vm& vm);  // String / Number / Boolean / Math / JSON / RegExp

namespace {

constexpr std::string_view kSymIterator = "\x01Symbol.iterator";
constexpr std::string_view kSymHasInstance = "\x01Symbol.hasInstance";

bool check(Vm& vm, const Completion& c) {
    if (c.kind == CompletionKind::kThrow) vm.rethrow(c);
    return c.kind != CompletionKind::kThrow;
}

double to_num(CallContext& ctx, Value v, double fallback_nan = true) {
    Completion c;
    const double d = ctx.vm.to_number(v, c);
    if (!check(ctx.vm, c)) return 0.0;
    (void)fallback_nan;
    return d;
}

std::string to_str(CallContext& ctx, Value v) {
    Completion c;
    return ctx.vm.to_utf8(v, c);
}

double to_int(CallContext& ctx, Value v) {
    Completion c;
    return ctx.vm.to_integer_or_infinity(v, c);
}

size_t get_length(CallContext& ctx, Value obj) {
    Completion c;
    Value lv = ctx.vm.get_prop(obj, "length", c);
    if (!check(ctx.vm, c)) return 0;
    const double d = ctx.vm.to_integer_or_infinity(lv, c);
    if (!check(ctx.vm, c) || d <= 0) return 0;
    if (d >= static_cast<double>(ctx.vm.limits().max_array_length))
        return ctx.vm.limits().max_array_length;
    return static_cast<size_t>(d);
}

bool set_length(CallContext& ctx, Value obj, size_t len) {
    Completion c;
    return ctx.vm.set_prop(obj, "length", Value(static_cast<double>(len)), true, c);
}

bool has_index(CallContext& ctx, Value obj, size_t i) {
    Completion c;
    return ctx.vm.has_prop(obj, std::to_string(i), c);
}

Value get_index(CallContext& ctx, Value obj, size_t i) {
    Completion c;
    return ctx.vm.get_prop(obj, std::to_string(i), c);
}

bool put_index(CallContext& ctx, Value obj, size_t i, Value v) {
    Completion c;
    return ctx.vm.set_prop(obj, std::to_string(i), v, true, c);
}

bool del_index(CallContext& ctx, Value obj, size_t i) {
    Completion c;
    if (!obj.is_object()) return true;
    Object* o = obj.as_object();
    Completion cc;
    if (const Property* p = o->props.find(std::to_string(i)); p && !p->configurable()) {
        return false;
    }
    ctx.vm.delete_prop(obj, std::to_string(i), cc);
    ctx.vm.take_exception();
    return true;
}

size_t normalize_index(double rel, size_t len) {
    if (std::isnan(rel)) return 0;
    if (rel < 0) {
        const double pos = static_cast<double>(len) + rel;
        return pos <= 0 ? 0 : static_cast<size_t>(pos);
    }
    return rel >= static_cast<double>(len) ? len : static_cast<size_t>(rel);
}

// ---- Object ----

Value native_object_ctor(CallContext& ctx) {
    if (ctx.arg(0).is_nullish()) return Value(ctx.vm.new_object(ctx.vm.builtins.object_proto));
    Completion c;
    Object* o = ctx.vm.to_object(ctx.arg(0), c);
    return o ? Value(o) : Value();
}

Value native_object_proto_toString(CallContext& ctx) {
    const Value t = ctx.this_val;
    if (t.is_undefined()) return ctx.vm.str("[object Undefined]");
    if (t.is_null()) return ctx.vm.str("[object Null]");
    std::string tag = "Object";
    if (t.is_bool()) tag = "Boolean";
    else if (t.is_number()) tag = "Number";
    else if (t.is_string()) tag = "String";
    else if (Object* o = t.as_object()) {
        if (o->kind == ObjKind::kArray) tag = "Array";
        else if (o->callable()) tag = "Function";
        else if (o->kind == ObjKind::kError) tag = "Error";
        else if (o->kind == ObjKind::kRegExp) tag = "RegExp";
        else if (o->kind == ObjKind::kPromise) tag = "Promise";
        else if (!o->class_name.empty() && o->class_name != "Object") tag = o->class_name;
    }
    return ctx.vm.str_owned("[object " + tag + "]");
}

Value native_object_valueOf(CallContext& ctx) {
    Completion c;
    Object* o = ctx.vm.to_object(ctx.this_val, c);
    return o ? Value(o) : Value();
}

Value native_hasOwnProperty(CallContext& ctx) {
    if (ctx.this_val.is_nullish())
        return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    Completion c;
    const std::string key = to_str(ctx, ctx.arg(0));
    if (ctx.vm.has_exception()) return {};
    Object* o = ctx.this_val.as_object();
    if (o) {
        if (o->props.find(key)) return Value(true);
        uint32_t idx = 0;
        if (auto* ad = o->as_array(); ad && parse_array_index(key, idx))
            return Value(idx < ad->present.size() && ad->present[idx]);
        if (key == "length" && (o->kind == ObjKind::kArray)) return Value(true);
        if (auto* bx = std::get_if<BoxedData>(&o->data); bx && bx->primitive.is_string() &&
                                                         parse_array_index(key, idx)) {
            return Value(idx < bx->primitive.u.string->u16_length());
        }
        return Value(false);
    }
    if (ctx.this_val.is_string()) {
        if (key == "length") return Value(true);
        uint32_t idx = 0;
        if (parse_array_index(key, idx)) return Value(idx < ctx.this_val.u.string->u16_length());
    }
    return Value(false);
}

Value native_propertyIsEnumerable(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return Value(false);
    const std::string key = to_str(ctx, ctx.arg(0));
    if (const Property* p = ctx.this_val.as_object()->props.find(key))
        return Value(p->enumerable() && (key.empty() || key[0] != '\x01'));
    return Value(false);
}

Value native_isPrototypeOf(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return Value(false);
    Completion c;
    Object* self = ctx.vm.to_object(ctx.this_val, c);
    if (!self) return {};
    Object* cur = ctx.arg(0).as_object()->prototype;
    int guard = 0;
    while (cur && guard++ < 2048) {
        if (cur == self) return Value(true);
        cur = cur->prototype;
    }
    return Value(false);
}

std::vector<Value> collect_own_entries(CallContext& ctx, Value target, int mode) {
    std::vector<Value> out;
    Completion c;
    Object* o = ctx.vm.to_object(target, c);
    if (!o) return out;
    std::vector<std::pair<uint32_t, Value>> indexed;
    std::vector<std::string> names;
    if (auto* ad = o->as_array()) {
        for (size_t i = 0; i < ad->present.size(); ++i) {
            if (ad->present[i]) indexed.emplace_back(static_cast<uint32_t>(i), ad->elems[i]);
        }
    }
    if (auto* bx = std::get_if<BoxedData>(&o->data); bx && bx->primitive.is_string()) {
        const std::u16string u = utf8_to_u16(bx->primitive.u.string->utf8);
        for (size_t i = 0; i < u.size(); ++i) {
            indexed.emplace_back(static_cast<uint32_t>(i),
                                 ctx.vm.str_owned(u16_to_utf8(std::u16string_view(u).substr(i, 1))));
        }
    }
    for (const auto& s : o->props.slots()) {
        if (!s.prop.enumerable() || (!s.key.empty() && s.key[0] == '\x01')) continue;
        uint32_t idx = 0;
        if (!parse_array_index(s.key, idx)) names.push_back(s.key);
        else {
            bool dense_covered = (o->as_array() && idx < o->as_array()->present.size() &&
                                  o->as_array()->present[idx]) ||
                                 (o->kind == ObjKind::kBoxedPrimitive);
            if (!dense_covered) {
                Value v = ctx.vm.get_prop(Value(o), s.key, c);
                indexed.emplace_back(idx, v);
            }
        }
    }
    if (o->host_kind && ctx.vm.host_keys_hook) {
        for (const auto& hk : ctx.vm.host_keys_hook(ctx.vm, o, true)) {
            if (hk.empty() || hk[0] == '\x01' || o->props.find(hk)) continue;
            uint32_t idx = 0;
            if (!parse_array_index(hk, idx)) names.push_back(hk);
            else {
                bool dense_covered = (o->as_array() && idx < o->as_array()->present.size() &&
                                      o->as_array()->present[idx]);
                if (!dense_covered) {
                    Value v = ctx.vm.get_prop(Value(o), hk, c);
                    if (!check(ctx.vm, c)) return {};
                    indexed.emplace_back(idx, v);
                }
            }
        }
    }
    std::sort(indexed.begin(), indexed.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    auto emit = [&](const std::string& k, Value v) {
        if (mode == 0) out.push_back(ctx.vm.str(k));
        else if (mode == 1) out.push_back(v);
        else out.push_back(Value(ctx.vm.new_array({ctx.vm.str(k), v})));
    };
    for (const auto& [i, v] : indexed) emit(std::to_string(i), v);
    for (const auto& k : names) {
        Value v = ctx.vm.get_prop(Value(o), k, c);
        if (!check(ctx.vm, c)) return {};
        emit(k, v);
    }
    return out;
}

Value native_object_keys(CallContext& ctx) {
    Completion c;
    if (ctx.arg(0).is_nullish()) return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    (void)c;
    return Value(ctx.vm.new_array(collect_own_entries(ctx, ctx.arg(0), 0)));
}

Value native_object_values(CallContext& ctx) {
    if (ctx.arg(0).is_nullish()) return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    return Value(ctx.vm.new_array(collect_own_entries(ctx, ctx.arg(0), 1)));
}

Value native_object_entries(CallContext& ctx) {
    if (ctx.arg(0).is_nullish()) return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    return Value(ctx.vm.new_array(collect_own_entries(ctx, ctx.arg(0), 2)));
}

Value native_object_fromEntries(CallContext& ctx) {
    Completion c;
    auto items = ctx.vm.iter_values(ctx.arg(0), c);
    if (!check(ctx.vm, c)) return {};
    Object* obj = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    for (const auto& entry : items) {
        if (!entry.is_object()) return ctx.vm.raise("TypeError", "Iterator value is not an entry object");
        Value k = ctx.vm.get_prop(entry, "0", c);
        Value v = ctx.vm.get_prop(entry, "1", c);
        if (!check(ctx.vm, c)) return {};
        ctx.vm.set_prop(Value(obj), to_str(ctx, k), v, true, c);
        if (!check(ctx.vm, c)) return {};
    }
    return Value(obj);
}

Value native_object_assign(CallContext& ctx) {
    if (ctx.arg(0).is_nullish()) return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    Completion c;
    Value target = Value(ctx.vm.to_object(ctx.arg(0), c));
    for (size_t s = 1; s < ctx.args.size(); ++s) {
        if (ctx.args[s].is_nullish()) continue;
        Object* src = ctx.vm.to_object(ctx.args[s], c);
        if (auto* ad = src->as_array()) {
            for (size_t i = 0; i < ad->present.size(); ++i) {
                if (ad->present[i])
                    ctx.vm.set_prop(target, std::to_string(i), ad->elems[i], true, c);
            }
        }
        if (auto* bx = std::get_if<BoxedData>(&src->data); bx && bx->primitive.is_string()) {
            const std::u16string u = utf8_to_u16(bx->primitive.u.string->utf8);
            for (size_t i = 0; i < u.size(); ++i)
                ctx.vm.set_prop(target, std::to_string(i),
                                ctx.vm.str_owned(u16_to_utf8(std::u16string_view(u).substr(i, 1))),
                                true, c);
        }
        for (const auto& slot : src->props.slots()) {
            if (!slot.prop.enumerable()) continue;
            Value v = ctx.vm.get_prop(Value(src), slot.key, c);
            if (!check(ctx.vm, c)) return {};
            ctx.vm.set_prop(target, slot.key, v, true, c);
            if (!check(ctx.vm, c)) return {};
        }
    }
    return target;
}

Value native_object_create(CallContext& ctx) {
    Object* proto = nullptr;
    if (!ctx.arg(0).is_null()) {
        if (!ctx.arg(0).is_object())
            return ctx.vm.raise("TypeError", "Object prototype may only be an Object or null");
        proto = ctx.arg(0).as_object();
    }
    Object* o = ctx.vm.new_object(proto);
    if (ctx.arg(1).is_object()) {
        Completion c;
        Value def = ctx.vm.get_prop(Value(ctx.vm.builtins.object_ctor), "defineProperties", c);
        if (def.is_object()) ctx.vm.call(def, {}, {Value(o), ctx.arg(1)}, c);
    }
    return Value(o);
}

bool apply_descriptor(CallContext& ctx, Object* target, const std::string& key, Value desc) {
    if (!desc.is_object()) {
        ctx.vm.raise("TypeError", "Property description must be an object");
        return false;
    }
    Completion c;
    Property next;
    bool has_any = false;
    const Property* old = target->props.find(key);
    if (old) next = *old;
    bool want_accessor = false, want_data = false;
    auto has = [&](const char* k) { return target != nullptr && desc.as_object()->props.find(k) != nullptr; };
    if (has("get") || has("set")) {
        want_accessor = true;
        has_any = true;
        Value g = ctx.vm.get_prop(desc, "get", c);
        Value s = ctx.vm.get_prop(desc, "set", c);
        if (!g.is_undefined() && (!g.is_object() || !g.as_object()->callable())) {
            ctx.vm.raise("TypeError", "Getter must be a function");
            return false;
        }
        if (!s.is_undefined() && (!s.is_object() || !s.as_object()->callable())) {
            ctx.vm.raise("TypeError", "Setter must be a function");
            return false;
        }
        if (!old) next = Property{};
        next.accessor = true;
        next.getter = g.is_object() ? g.as_object() : nullptr;
        next.setter = s.is_object() ? s.as_object() : nullptr;
    }
    if (has("value") || has("writable")) {
        want_data = true;
        has_any = true;
        if (!old) next = Property{{}, nullptr, nullptr, 0, false};
        if (has("value")) next.value = ctx.vm.get_prop(desc, "value", c);
        if (has("writable"))
            next.attrs = static_cast<uint8_t>(ctx.vm.to_boolean(ctx.vm.get_prop(desc, "writable", c))
                                                  ? (next.attrs | kWritable)
                                                  : (next.attrs & ~kWritable));
    }
    if (want_accessor && want_data) {
        ctx.vm.raise("TypeError", "Invalid property descriptor: cannot both specify accessors and a value/writable");
        return false;
    }
    if (!old && !want_accessor) next = Property{{}, nullptr, nullptr, 0, false};
    if (has("enumerable")) {
        has_any = true;
        if (ctx.vm.to_boolean(ctx.vm.get_prop(desc, "enumerable", c))) next.attrs |= kEnumerable;
        else next.attrs &= static_cast<uint8_t>(~kEnumerable);
    }
    if (has("configurable")) {
        has_any = true;
        if (ctx.vm.to_boolean(ctx.vm.get_prop(desc, "configurable", c))) next.attrs |= kConfigurable;
        else next.attrs &= static_cast<uint8_t>(~kConfigurable);
    }
    if (old && !old->configurable()) {
        if (next.configurable() || next.enumerable() != old->enumerable()) {
            ctx.vm.raise("TypeError", "Cannot redefine non-configurable property '" + key + "'");
            return false;
        }
        if (!old->accessor && !old->writable() &&
            (next.writable() || (has("value") && !next.value.same_value(old->value)))) {
            ctx.vm.raise("TypeError", "Cannot modify non-writable property '" + key + "'");
            return false;
        }
    }
    if (!has_any && !old) return true;
    if (!old && next.accessor) next.attrs &= static_cast<uint8_t>(kEnumerable | kConfigurable);
    if (target->kind == ObjKind::kArray && key == "length") {
        Completion cc;
        return ctx.vm.set_prop(Value(target), "length", next.value, true, cc);
    }
    target->props.set(key, next);
    return true;
}

Value native_object_defineProperty(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return ctx.vm.raise("TypeError", "Object.defineProperty called on non-object");
    const std::string key = to_str(ctx, ctx.arg(1));
    if (ctx.vm.has_exception()) return {};
    if (!apply_descriptor(ctx, ctx.arg(0).as_object(), key, ctx.arg(2))) return {};
    return ctx.arg(0);
}

Value native_object_defineProperties(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return ctx.vm.raise("TypeError", "Object.defineProperties called on non-object");
    if (ctx.arg(1).is_nullish()) return ctx.vm.raise("TypeError", "Properties must be an object");
    Object* target = ctx.arg(0).as_object();
    Completion c;
    Object* descs = ctx.vm.to_object(ctx.arg(1), c);
    for (const auto& s : descs->props.slots()) {
        if (!s.prop.enumerable()) continue;
        Value d = ctx.vm.get_prop(Value(descs), s.key, c);
        if (!apply_descriptor(ctx, target, s.key, d)) return {};
    }
    return ctx.arg(0);
}

Value native_object_getOwnPropertyDescriptor(CallContext& ctx) {
    Completion c;
    Object* o = ctx.vm.to_object(ctx.arg(0), c);
    if (!o) return {};
    const std::string key = to_str(ctx, ctx.arg(1));
    const Property* p = o->props.find(key);
    if (!p) {
        uint32_t idx = 0;
        if (auto* ad = o->as_array(); ad && parse_array_index(key, idx) && idx < ad->present.size() &&
            ad->present[idx]) {
            Object* d = ctx.vm.new_object(ctx.vm.builtins.object_proto);
            ctx.vm.define_own(d, "value", Property{ad->elems[idx]});
            ctx.vm.define_own(d, "writable", Property{Value(true)});
            ctx.vm.define_own(d, "enumerable", Property{Value(true)});
            ctx.vm.define_own(d, "configurable", Property{Value(true)});
            return Value(d);
        }
        if (o->kind == ObjKind::kArray && key == "length") {
            Object* d = ctx.vm.new_object(ctx.vm.builtins.object_proto);
            ctx.vm.define_own(d, "value", Property{Value(static_cast<double>(o->as_array()->elems.size()))});
            ctx.vm.define_own(d, "writable", Property{Value(true)});
            ctx.vm.define_own(d, "enumerable", Property{Value(false)});
            ctx.vm.define_own(d, "configurable", Property{Value(false)});
            return Value(d);
        }
        return {};
    }
    Object* d = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    if (p->accessor) {
        ctx.vm.define_own(d, "get", Property{p->getter ? Value(p->getter) : Value()});
        ctx.vm.define_own(d, "set", Property{p->setter ? Value(p->setter) : Value()});
    } else {
        ctx.vm.define_own(d, "value", Property{p->value});
        ctx.vm.define_own(d, "writable", Property{Value(p->writable())});
    }
    ctx.vm.define_own(d, "enumerable", Property{Value(p->enumerable())});
    ctx.vm.define_own(d, "configurable", Property{Value(p->configurable())});
    return Value(d);
}

Value native_object_getOwnPropertyNames(CallContext& ctx) {
    Completion c;
    Object* o = ctx.vm.to_object(ctx.arg(0), c);
    if (!o) return {};
    std::vector<Value> keys;
    if (auto* ad = o->as_array()) {
        for (size_t i = 0; i < ad->present.size(); ++i) {
            if (ad->present[i]) keys.push_back(ctx.vm.str(std::to_string(i)));
        }
    }
    for (const auto& k : o->props.own_keys(false)) {
        if (!k.empty() && k[0] == '\x01') continue;
        keys.push_back(ctx.vm.str(k));
    }
    if (o->host_kind && ctx.vm.host_keys_hook) {
        for (const auto& hk : ctx.vm.host_keys_hook(ctx.vm, o, false)) {
            if (!hk.empty() && hk[0] != '\x01' && !o->props.find(hk)) keys.push_back(ctx.vm.str(hk));
        }
    }
    if (o->kind == ObjKind::kArray) keys.push_back(ctx.vm.str("length"));
    return Value(ctx.vm.new_array(std::move(keys)));
}

Value native_object_getPrototypeOf(CallContext& ctx) {
    Completion c;
    Object* o = ctx.vm.to_object(ctx.arg(0), c);
    if (!o) return {};
    return o->prototype ? Value(o->prototype) : Value(nullptr);
}

Value native_object_setPrototypeOf(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return ctx.vm.raise("TypeError", "Object.setPrototypeOf called on non-object");
    if (!ctx.arg(1).is_object() && !ctx.arg(1).is_null())
        return ctx.vm.raise("TypeError", "Prototype must be an object or null");
    Object* o = ctx.arg(0).as_object();
    Object* np = ctx.arg(1).is_object() ? ctx.arg(1).as_object() : nullptr;
    for (Object* cur = np; cur; cur = cur->prototype) {
        if (cur == o) return ctx.vm.raise("TypeError", "Cyclic __proto__ value");
    }
    if (!o->extensible && o->prototype != np)
        return ctx.vm.raise("TypeError", "Object is not extensible");
    o->prototype = np;
    return ctx.arg(0);
}

Value native_proto_get(CallContext& ctx) {
    if (ctx.this_val.is_nullish()) return ctx.vm.raise("TypeError", "Cannot read __proto__ of null/undefined");
    Completion c;
    Object* o = ctx.vm.to_object(ctx.this_val, c);
    return o && o->prototype ? Value(o->prototype) : Value(nullptr);
}

Value native_proto_set(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return {};
    if (!ctx.arg(0).is_object() && !ctx.arg(0).is_null()) return {};
    Object* o = ctx.this_val.as_object();
    Object* np = ctx.arg(0).is_object() ? ctx.arg(0).as_object() : nullptr;
    for (Object* cur = np; cur; cur = cur->prototype) {
        if (cur == o) return ctx.vm.raise("TypeError", "Cyclic __proto__ value");
    }
    o->prototype = np;
    return {};
}

Value native_object_freeze(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return ctx.arg(0);
    Object* o = ctx.arg(0).as_object();
    o->extensible = false;
    for (const auto& s : o->props.slots()) {
        Property* p = o->props.find(s.key);
        p->attrs &= static_cast<uint8_t>(~(kWritable | kConfigurable));
    }
    return ctx.arg(0);
}

Value native_object_isFrozen(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return Value(true);
    Object* o = ctx.arg(0).as_object();
    if (o->extensible) return Value(false);
    for (const auto& s : o->props.slots()) {
        if (s.prop.configurable() || (!s.prop.accessor && s.prop.writable())) return Value(false);
    }
    return Value(true);
}

Value native_object_hasOwn(CallContext& ctx) {
    if (ctx.arg(0).is_nullish()) return ctx.vm.raise("TypeError", "Cannot convert undefined or null to object");
    Completion c;
    Object* o = ctx.vm.to_object(ctx.arg(0), c);
    return ctx.vm.call(
        ctx.vm.get_prop(Value(ctx.vm.builtins.object_proto), "hasOwnProperty", c), Value(o),
        {ctx.arg(1)}, c);
}

Value native_object_is(CallContext& ctx) { return Value(ctx.arg(0).same_value(ctx.arg(1))); }

// ---- Function.prototype ----

Value native_function_call(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->callable())
        return ctx.vm.raise("TypeError", "Function.prototype.call called on non-callable");
    std::vector<Value> args;
    if (ctx.args.size() > 1) args.assign(ctx.args.begin() + 1, ctx.args.end());
    Completion c;
    return ctx.vm.call(ctx.this_val, ctx.arg(0), args, c);
}

Value native_function_apply(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->callable())
        return ctx.vm.raise("TypeError", "Function.prototype.apply called on non-callable");
    std::vector<Value> args;
    if (!ctx.arg(1).is_nullish()) {
        if (!ctx.arg(1).is_object()) return ctx.vm.raise("TypeError", "CreateListFromArrayLike called on non-object");
        const size_t n = get_length(ctx, ctx.arg(1));
        args.reserve(n);
        for (size_t i = 0; i < n; ++i) args.push_back(get_index(ctx, ctx.arg(1), i));
    }
    Completion c;
    return ctx.vm.call(ctx.this_val, ctx.arg(0), args, c);
}

Value native_function_bind(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->callable())
        return ctx.vm.raise("TypeError", "Bind must be called on a function");
    Object* bf = ctx.vm.new_object(ctx.vm.builtins.function_proto, ObjKind::kBoundFunction);
    BoundData bd;
    bd.target = ctx.this_val;
    bd.bound_this = ctx.arg(0);
    if (ctx.args.size() > 1) bd.bound_args.assign(ctx.args.begin() + 1, ctx.args.end());
    bf->data = std::move(bd);
    const std::string name = ctx.this_val.as_object()->class_name;
    bf->class_name = "bound " + name;
    ctx.vm.define_own(bf, "name", Property{ctx.vm.str_owned("bound " + name), nullptr, nullptr, kConfigurable, false});
    return Value(bf);
}

Value native_function_toString(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->callable())
        return ctx.vm.raise("TypeError", "Function.prototype.toString requires a function");
    Object* f = ctx.this_val.as_object();
    const std::string name = f->class_name;
    if (f->kind == ObjKind::kNativeFunction)
        return ctx.vm.str_owned("function " + name + "() { [native code] }");
    if (f->kind == ObjKind::kBoundFunction)
        return ctx.vm.str("function () { [native code] }");
    if (auto* fd = f->as_function()) {
        if (fd->is_arrow) return ctx.vm.str_owned("(" + name + ") => { ... }");
        return ctx.vm.str_owned((fd->is_async ? "async function " : "function ") + name + "() { ... }");
    }
    return ctx.vm.str("function () {}");
}

Value native_has_instance(CallContext& ctx) {
    if (!ctx.arg(0).is_object()) return Value(false);
    Completion c;
    Value fn = ctx.this_val;
    while (fn.is_object() && fn.as_object()->as_bound()) fn = fn.as_object()->as_bound()->target;
    Value proto = ctx.vm.get_prop(fn, "prototype", c);
    if (!proto.is_object()) return Value(false);
    Object* cur = ctx.arg(0).as_object()->prototype;
    while (cur) {
        if (cur == proto.as_object()) return Value(true);
        cur = cur->prototype;
    }
    return Value(false);
}

// ---- Array ----

Value native_array_ctor(CallContext& ctx) {
    if (ctx.args.size() == 1 && ctx.arg(0).is_number()) {
        const double d = ctx.arg(0).as_number();
        if (d < 0 || d != std::floor(d) || d > ctx.vm.limits().max_array_length) {
            return ctx.vm.raise("RangeError", "Invalid array length");
        }
        Object* a = ctx.vm.new_array();
        a->as_array()->elems.resize(static_cast<size_t>(d));
        a->as_array()->present.resize(static_cast<size_t>(d), false);
        return Value(a);
    }
    return Value(ctx.vm.new_array(ctx.args));
}

Value native_array_isArray(CallContext& ctx) {
    return Value(ctx.arg(0).is_object() && ctx.arg(0).as_object()->kind == ObjKind::kArray);
}

Value native_array_of(CallContext& ctx) { return Value(ctx.vm.new_array(ctx.args)); }

Value native_array_from(CallContext& ctx) {
    Completion c;
    Value src = ctx.arg(0);
    if (src.is_nullish()) return ctx.vm.raise("TypeError", "Array.from requires an array-like or iterable");
    Value map_fn = ctx.arg(1);
    if (!map_fn.is_undefined() && (!map_fn.is_object() || !map_fn.as_object()->callable()))
        return ctx.vm.raise("TypeError", "Array.from mapFn must be a function");
    std::vector<Value> items;
    bool is_iter = false;
    if (src.is_string()) is_iter = true;
    else {
        Value it = ctx.vm.get_prop(src, kSymIterator, c);
        if (!check(ctx.vm, c)) return {};
        is_iter = !it.is_nullish();
    }
    if (is_iter) {
        items = ctx.vm.iter_values(src, c);
        if (!check(ctx.vm, c)) return {};
    } else {
        const size_t len = get_length(ctx, src);
        for (size_t i = 0; i < len; ++i) items.push_back(get_index(ctx, src, i));
    }
    if (!map_fn.is_undefined()) {
        for (size_t i = 0; i < items.size(); ++i) {
            items[i] = ctx.vm.call(map_fn, ctx.arg(2), {items[i], Value(static_cast<double>(i))}, c);
            if (!check(ctx.vm, c)) return {};
        }
    }
    return Value(ctx.vm.new_array(std::move(items)));
}

Value native_array_values(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    std::vector<Value> vals;
    vals.reserve(len);
    for (size_t i = 0; i < len; ++i) vals.push_back(get_index(ctx, ctx.this_val, i));
    return Value(ctx.vm.make_array_iterator(std::move(vals), 0));
}

Value native_array_keys(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    std::vector<Value> vals(len);
    return Value(ctx.vm.make_array_iterator(std::move(vals), 1));
}

Value native_array_entries(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    std::vector<Value> vals;
    vals.reserve(len);
    for (size_t i = 0; i < len; ++i) vals.push_back(get_index(ctx, ctx.this_val, i));
    return Value(ctx.vm.make_array_iterator(std::move(vals), 2));
}

Value native_array_push(CallContext& ctx) {
    if (ctx.this_val.is_nullish()) return ctx.vm.raise("TypeError", "Array.prototype.push on null/undefined");
    size_t len = get_length(ctx, ctx.this_val);
    for (const Value& v : ctx.args) {
        if (len >= ctx.vm.limits().max_array_length) return ctx.vm.raise("RangeError", "Array size limit exceeded");
        put_index(ctx, ctx.this_val, len++, v);
    }
    set_length(ctx, ctx.this_val, len);
    return Value(static_cast<double>(len));
}

Value native_array_pop(CallContext& ctx) {
    size_t len = get_length(ctx, ctx.this_val);
    if (len == 0) {
        set_length(ctx, ctx.this_val, 0);
        return {};
    }
    --len;
    Value v = get_index(ctx, ctx.this_val, len);
    del_index(ctx, ctx.this_val, len);
    set_length(ctx, ctx.this_val, len);
    return v;
}

Value native_array_shift(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    if (len == 0) {
        set_length(ctx, ctx.this_val, 0);
        return {};
    }
    Value first = get_index(ctx, ctx.this_val, 0);
    for (size_t i = 1; i < len; ++i) {
        if (has_index(ctx, ctx.this_val, i)) put_index(ctx, ctx.this_val, i - 1, get_index(ctx, ctx.this_val, i));
        else del_index(ctx, ctx.this_val, i - 1);
    }
    del_index(ctx, ctx.this_val, len - 1);
    set_length(ctx, ctx.this_val, len - 1);
    return first;
}

Value native_array_unshift(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const size_t cnt = ctx.args.size();
    if (cnt == 0) return Value(static_cast<double>(len));
    if (len + cnt > ctx.vm.limits().max_array_length) return ctx.vm.raise("RangeError", "Array size limit exceeded");
    for (size_t i = len; i > 0; --i) {
        if (has_index(ctx, ctx.this_val, i - 1)) put_index(ctx, ctx.this_val, i - 1 + cnt, get_index(ctx, ctx.this_val, i - 1));
        else del_index(ctx, ctx.this_val, i - 1 + cnt);
    }
    for (size_t i = 0; i < cnt; ++i) put_index(ctx, ctx.this_val, i, ctx.args[i]);
    set_length(ctx, ctx.this_val, len + cnt);
    return Value(static_cast<double>(len + cnt));
}

Value native_array_join(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const std::string sep = ctx.arg(0).is_undefined() ? "," : to_str(ctx, ctx.arg(0));
    std::string out;
    for (size_t i = 0; i < len; ++i) {
        if (!ctx.vm.consume_step()) return {};
        if (i > 0) out += sep;
        Value v = get_index(ctx, ctx.this_val, i);
        if (!v.is_nullish()) out += to_str(ctx, v);
        if (out.size() > ctx.vm.limits().max_string_bytes) return ctx.vm.raise("RangeError", "join result too large");
    }
    return ctx.vm.str_owned(std::move(out));
}

Value native_array_toString(CallContext& ctx) {
    Completion c;
    Value join = ctx.vm.get_prop(ctx.this_val, "join", c);
    if (join.is_object() && join.as_object()->callable()) return ctx.vm.call(join, ctx.this_val, {}, c);
    return native_object_proto_toString(ctx);
}

Value native_array_slice(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const size_t start = normalize_index(ctx.arg(0).is_undefined() ? 0.0 : to_int(ctx, ctx.arg(0)), len);
    const size_t end = normalize_index(ctx.arg(1).is_undefined() ? static_cast<double>(len) : to_int(ctx, ctx.arg(1)), len);
    std::vector<Value> out;
    for (size_t i = start; i < end; ++i) {
        if (has_index(ctx, ctx.this_val, i)) out.push_back(get_index(ctx, ctx.this_val, i));
        else out.push_back(Value());  // holes become empty slots on define_own via length below
    }
    Object* arr = ctx.vm.new_array();
    for (size_t i = start; i < end; ++i) {
        if (has_index(ctx, ctx.this_val, i)) put_index(ctx, Value(arr), i - start, get_index(ctx, ctx.this_val, i));
        else arr->as_array()->elems.emplace_back(), arr->as_array()->present.push_back(false);
    }
    return Value(arr);
}

Value native_array_splice(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const size_t start = normalize_index(ctx.arg(0).is_undefined() ? 0.0 : to_int(ctx, ctx.arg(0)), len);
    size_t del_count = 0;
    if (ctx.args.empty()) del_count = 0;
    else if (ctx.args.size() == 1) del_count = len - start;
    else {
        const double dc = to_int(ctx, ctx.arg(1));
        del_count = dc <= 0 ? 0 : static_cast<size_t>(std::min(dc, static_cast<double>(len - start)));
    }
    std::vector<Value> insert;
    if (ctx.args.size() > 2) insert.assign(ctx.args.begin() + 2, ctx.args.end());
    Object* removed = ctx.vm.new_array();
    for (size_t i = 0; i < del_count; ++i) {
        if (has_index(ctx, ctx.this_val, start + i))
            put_index(ctx, Value(removed), i, get_index(ctx, ctx.this_val, start + i));
    }
    const size_t new_len = len - del_count + insert.size();
    if (new_len > ctx.vm.limits().max_array_length) return ctx.vm.raise("RangeError", "Array size limit exceeded");
    if (insert.size() < del_count) {
        for (size_t i = start; i + del_count < len; ++i) {
            if (has_index(ctx, ctx.this_val, i + del_count))
                put_index(ctx, ctx.this_val, i + insert.size(), get_index(ctx, ctx.this_val, i + del_count));
            else del_index(ctx, ctx.this_val, i + insert.size());
        }
        for (size_t i = len; i > new_len; --i) del_index(ctx, ctx.this_val, i - 1);
    } else if (insert.size() > del_count) {
        for (size_t i = len; i > start + del_count; --i) {
            const size_t from = i - 1, to = i - 1 + insert.size() - del_count;
            if (has_index(ctx, ctx.this_val, from)) put_index(ctx, ctx.this_val, to, get_index(ctx, ctx.this_val, from));
            else del_index(ctx, ctx.this_val, to);
        }
    }
    for (size_t i = 0; i < insert.size(); ++i) put_index(ctx, ctx.this_val, start + i, insert[i]);
    set_length(ctx, ctx.this_val, new_len);
    return Value(removed);
}

Value native_array_concat(CallContext& ctx) {
    Object* out = ctx.vm.new_array();
    size_t n = 0;
    auto append_one = [&](Value v) {
        if (v.is_object() && v.as_object()->kind == ObjKind::kArray) {
            const size_t len = get_length(ctx, v);
            for (size_t i = 0; i < len; ++i) {
                if (has_index(ctx, v, i)) put_index(ctx, Value(out), n, get_index(ctx, v, i));
                else out->as_array()->elems.emplace_back(), out->as_array()->present.push_back(false);
                ++n;
            }
        } else {
            put_index(ctx, Value(out), n++, v);
        }
    };
    append_one(ctx.this_val);
    for (const Value& a : ctx.args) append_one(a);
    set_length(ctx, Value(out), n);
    return Value(out);
}

Value native_array_indexOf(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    if (len == 0) return Value(-1.0);
    size_t i = normalize_index(ctx.arg(1).is_undefined() ? 0.0 : to_int(ctx, ctx.arg(1)), len);
    const bool includes = ctx.callee->class_name == "includes";
    for (; i < len; ++i) {
        if (!ctx.vm.consume_step()) return {};
        if (!includes && !has_index(ctx, ctx.this_val, i)) continue;
        Value v = get_index(ctx, ctx.this_val, i);
        if (includes ? v.same_value(ctx.arg(0)) : v.strict_equals(ctx.arg(0)))
            return includes ? Value(true) : Value(static_cast<double>(i));
    }
    return includes ? Value(false) : Value(-1.0);
}

Value native_array_lastIndexOf(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    if (len == 0) return Value(-1.0);
    double from = ctx.arg(1).is_undefined() ? static_cast<double>(len) - 1.0 : to_int(ctx, ctx.arg(1));
    int64_t i = from < 0 ? static_cast<int64_t>(len) + static_cast<int64_t>(from)
                         : std::min<int64_t>(static_cast<int64_t>(from), static_cast<int64_t>(len) - 1);
    for (; i >= 0; --i) {
        if (!ctx.vm.consume_step()) return {};
        if (!has_index(ctx, ctx.this_val, static_cast<size_t>(i))) continue;
        if (get_index(ctx, ctx.this_val, static_cast<size_t>(i)).strict_equals(ctx.arg(0)))
            return Value(static_cast<double>(i));
    }
    return Value(-1.0);
}

enum class ArrayIterOp { kForEach, kMap, kFilter, kSome, kEvery, kFind, kFindIndex, kFindLast, kReduce, kReduceRight };

Value run_array_iter(CallContext& ctx, ArrayIterOp op) {
    const size_t len = get_length(ctx, ctx.this_val);
    const bool is_reduce = op == ArrayIterOp::kReduce || op == ArrayIterOp::kReduceRight;
    Value cb = ctx.arg(0);
    if (!cb.is_object() || !cb.as_object()->callable())
        return ctx.vm.raise("TypeError", "callback must be a function");
    Completion c;
    Object* out_arr = (op == ArrayIterOp::kMap || op == ArrayIterOp::kFilter) ? ctx.vm.new_array() : nullptr;
    size_t out_n = 0;
    Value acc = ctx.arg(1);
    bool has_acc = !ctx.arg(1).is_undefined() || ctx.args.size() > 1;
    const bool right = op == ArrayIterOp::kReduceRight || op == ArrayIterOp::kFindLast;
    const bool visit_holes = op == ArrayIterOp::kFind || op == ArrayIterOp::kFindIndex || op == ArrayIterOp::kFindLast;
    for (size_t step = 0; step < len; ++step) {
        if (!ctx.vm.consume_step()) return {};
        const size_t i = right ? (len - 1 - step) : step;
        const bool present = visit_holes || has_index(ctx, ctx.this_val, i);
        if (!present) continue;
        Value v = get_index(ctx, ctx.this_val, i);
        const Value iv(static_cast<double>(i));
        if (is_reduce) {
            if (!has_acc) {
                acc = v;
                has_acc = true;
            } else {
                acc = ctx.vm.call(cb, {}, {acc, v, iv, ctx.this_val}, c);
                if (!check(ctx.vm, c)) return {};
            }
            continue;
        }
        Value r = ctx.vm.call(cb, ctx.arg(1), {v, iv, ctx.this_val}, c);
        if (!check(ctx.vm, c)) return {};
        switch (op) {
            case ArrayIterOp::kForEach: break;
            case ArrayIterOp::kMap: put_index(ctx, Value(out_arr), i, r); break;
            case ArrayIterOp::kFilter:
                if (ctx.vm.to_boolean(r)) put_index(ctx, Value(out_arr), out_n++, v);
                break;
            case ArrayIterOp::kSome:
                if (ctx.vm.to_boolean(r)) return Value(true);
                break;
            case ArrayIterOp::kEvery:
                if (!ctx.vm.to_boolean(r)) return Value(false);
                break;
            case ArrayIterOp::kFind:
            case ArrayIterOp::kFindLast:
                if (ctx.vm.to_boolean(r)) return v;
                break;
            case ArrayIterOp::kFindIndex:
                if (ctx.vm.to_boolean(r)) return iv;
                break;
            default: break;
        }
    }
    if (is_reduce) {
        if (!has_acc) return ctx.vm.raise("TypeError", "Reduce of empty array with no initial value");
        return acc;
    }
    if (out_arr) {
        set_length(ctx, Value(out_arr), op == ArrayIterOp::kMap ? len : out_n);
        return Value(out_arr);
    }
    if (op == ArrayIterOp::kSome) return Value(false);
    if (op == ArrayIterOp::kEvery) return Value(true);
    if (op == ArrayIterOp::kFindIndex) return Value(-1.0);
    return {};
}

Value native_array_forEach(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kForEach); }
Value native_array_map(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kMap); }
Value native_array_filter(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kFilter); }
Value native_array_some(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kSome); }
Value native_array_every(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kEvery); }
Value native_array_find(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kFind); }
Value native_array_findIndex(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kFindIndex); }
Value native_array_findLast(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kFindLast); }
Value native_array_reduce(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kReduce); }
Value native_array_reduceRight(CallContext& ctx) { return run_array_iter(ctx, ArrayIterOp::kReduceRight); }

Value native_array_reverse(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    for (size_t lo = 0; lo < len / 2; ++lo) {
        const size_t hi = len - 1 - lo;
        const bool hl = has_index(ctx, ctx.this_val, lo), hh = has_index(ctx, ctx.this_val, hi);
        Value vl = hl ? get_index(ctx, ctx.this_val, lo) : Value();
        Value vh = hh ? get_index(ctx, ctx.this_val, hi) : Value();
        if (hh) put_index(ctx, ctx.this_val, lo, vh); else del_index(ctx, ctx.this_val, lo);
        if (hl) put_index(ctx, ctx.this_val, hi, vl); else del_index(ctx, ctx.this_val, hi);
    }
    return ctx.this_val;
}

Value native_array_sort(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    Value cmp = ctx.arg(0);
    if (!cmp.is_undefined() && (!cmp.is_object() || !cmp.as_object()->callable()))
        return ctx.vm.raise("TypeError", "The comparison function must be either a function or undefined");
    std::vector<Value> defined;
    size_t undef_count = 0, hole_count = 0;
    for (size_t i = 0; i < len; ++i) {
        if (!has_index(ctx, ctx.this_val, i)) { ++hole_count; continue; }
        Value v = get_index(ctx, ctx.this_val, i);
        if (v.is_undefined()) ++undef_count;
        else defined.push_back(v);
    }
    // Stable merge sort so comparator inconsistencies never corrupt memory and ES2019 stability holds.
    std::vector<Value> buf(defined.size());
    Completion c;
    auto less = [&](const Value& a, const Value& b) -> bool {
        if (!cmp.is_undefined()) {
            Value r = ctx.vm.call(cmp, {}, {a, b}, c);
            return ctx.vm.to_number(r, c) < 0.0;
        }
        const std::u16string ua = utf8_to_u16(to_str(ctx, a));
        const std::u16string ub = utf8_to_u16(to_str(ctx, b));
        return ua < ub;
    };
    for (size_t width = 1; width < defined.size(); width *= 2) {
        for (size_t lo = 0; lo < defined.size(); lo += 2 * width) {
            const size_t mid = std::min(lo + width, defined.size());
            const size_t hi = std::min(lo + 2 * width, defined.size());
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (!ctx.vm.consume_step()) return {};
                if (!less(defined[j], defined[i])) buf[k++] = defined[i++];
                else buf[k++] = defined[j++];
                if (c.kind == CompletionKind::kThrow || ctx.vm.has_exception()) return {};
            }
            while (i < mid) buf[k++] = defined[i++];
            while (j < hi) buf[k++] = defined[j++];
        }
        defined = buf;
    }
    size_t w = 0;
    for (const auto& v : defined) put_index(ctx, ctx.this_val, w++, v);
    for (size_t u = 0; u < undef_count; ++u) put_index(ctx, ctx.this_val, w++, Value());
    for (size_t h = 0; h < hole_count; ++h) del_index(ctx, ctx.this_val, w++);
    return ctx.this_val;
}

Value native_array_fill(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const size_t start = normalize_index(ctx.arg(1).is_undefined() ? 0.0 : to_int(ctx, ctx.arg(1)), len);
    const size_t end = normalize_index(ctx.arg(2).is_undefined() ? static_cast<double>(len) : to_int(ctx, ctx.arg(2)), len);
    for (size_t i = start; i < end; ++i) put_index(ctx, ctx.this_val, i, ctx.arg(0));
    return ctx.this_val;
}

Value native_array_flat(CallContext& ctx) {
    const bool do_map = ctx.callee->class_name == "flatMap";
    const size_t len = get_length(ctx, ctx.this_val);
    double depth = 1.0;
    if (!do_map) {
        depth = ctx.arg(0).is_undefined() ? 1.0 : to_int(ctx, ctx.arg(0));
        if (depth < 0) depth = 0;
    }
    Object* out = ctx.vm.new_array();
    size_t n = 0;
    Value mapper = ctx.arg(0);
    if (do_map && (!mapper.is_object() || !mapper.as_object()->callable()))
        return ctx.vm.raise("TypeError", "flatMap mapper must be a function");
    Completion c;
    std::function<void(Value, double)> visit = [&](Value v, double d) {
        if (d > 0 && v.is_object() && v.as_object()->kind == ObjKind::kArray) {
            const size_t l = get_length(ctx, v);
            for (size_t i = 0; i < l; ++i) {
                if (!ctx.vm.consume_step()) return;
                if (has_index(ctx, v, i)) visit(get_index(ctx, v, i), d - 1.0);
            }
        } else {
            put_index(ctx, Value(out), n++, v);
        }
    };
    for (size_t i = 0; i < len; ++i) {
        if (!has_index(ctx, ctx.this_val, i)) continue;
        Value v = get_index(ctx, ctx.this_val, i);
        if (do_map) v = ctx.vm.call(mapper, ctx.arg(1), {v, Value(static_cast<double>(i)), ctx.this_val}, c);
        visit(v, depth);
    }
    set_length(ctx, Value(out), n);
    return Value(out);
}

Value native_array_at(CallContext& ctx) {
    const size_t len = get_length(ctx, ctx.this_val);
    const double rel = to_int(ctx, ctx.arg(0));
    int64_t idx = rel < 0 ? static_cast<int64_t>(len) + static_cast<int64_t>(rel) : static_cast<int64_t>(rel);
    if (idx < 0 || idx >= static_cast<int64_t>(len)) return {};
    return get_index(ctx, ctx.this_val, static_cast<size_t>(idx));
}

// ---- Error constructors ----

Value native_error_ctor(CallContext& ctx) {
    std::string name = "Error";
    if (ctx.new_target.is_object()) name = ctx.new_target.as_object()->class_name;
    else if (ctx.callee) name = ctx.callee->class_name;
    if (name == "bound Error" || name.empty()) name = "Error";
    const std::string msg = ctx.arg(0).is_undefined() ? "" : to_str(ctx, ctx.arg(0));
    return ctx.vm.make_error(name, msg);
}

Value native_error_toString(CallContext& ctx) {
    if (!ctx.this_val.is_object()) return ctx.vm.raise("TypeError", "Error.prototype.toString called on non-object");
    Completion c;
    Value nv = ctx.vm.get_prop(ctx.this_val, "name", c);
    Value mv = ctx.vm.get_prop(ctx.this_val, "message", c);
    const std::string name = nv.is_undefined() ? "Error" : to_str(ctx, nv);
    const std::string msg = mv.is_undefined() ? "" : to_str(ctx, mv);
    if (name.empty()) return ctx.vm.str_owned(msg);
    if (msg.empty()) return ctx.vm.str_owned(name);
    return ctx.vm.str_owned(name + ": " + msg);
}

// ---- Promise ----

Value native_promise_ctor(CallContext& ctx) {
    if (ctx.new_target.is_undefined())
        return ctx.vm.raise("TypeError", "Promise constructor cannot be invoked without 'new'");
    Value executor = ctx.arg(0);
    if (!executor.is_object() || !executor.as_object()->callable())
        return ctx.vm.raise("TypeError", "Promise resolver is not a function");
    Object* p = ctx.vm.new_promise();
    Object* res = ctx.vm.make_promise_capability(p, true);
    Object* rej = ctx.vm.make_promise_capability(p, false);
    Completion c;
    ctx.vm.call(executor, {}, {Value(res), Value(rej)}, c);
    if (c.kind == CompletionKind::kThrow) {
        Completion c2;
        ctx.vm.call(Value(rej), {}, {c.value}, c2);
    }
    return Value(p);
}

Value native_promise_then(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->as_promise())
        return ctx.vm.raise("TypeError", "Promise.prototype.then called on non-Promise");
    return Value(ctx.vm.promise_then(ctx.this_val.as_object(), ctx.arg(0), ctx.arg(1)));
}

Value native_promise_catch(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->as_promise())
        return ctx.vm.raise("TypeError", "Promise.prototype.catch called on non-Promise");
    return Value(ctx.vm.promise_then(ctx.this_val.as_object(), {}, ctx.arg(0)));
}

Value native_promise_finally(CallContext& ctx) {
    if (!ctx.this_val.is_object() || !ctx.this_val.as_object()->as_promise())
        return ctx.vm.raise("TypeError", "Promise.prototype.finally called on non-Promise");
    Value on_fin = ctx.arg(0);
    if (!on_fin.is_object() || !on_fin.as_object()->callable()) {
        return Value(ctx.vm.promise_then(ctx.this_val.as_object(), on_fin, on_fin));
    }
    // Implement finally via native wrapper that runs fn() and re-wraps result with .then(passThrough).
    auto make_handler = [&](bool is_reject) {
        Object* st = ctx.vm.new_object(ctx.vm.builtins.object_proto);
        ctx.vm.define_own(st, "fn", Property{on_fin});
        ctx.vm.define_own(st, "isReject", Property{Value(is_reject)});
        return ctx.vm.new_native("onFinally", [](CallContext& c2) -> Value {
            Vm& vm = c2.vm;
            Completion c;
            Value fn = vm.get_prop(Value(c2.closure_obj), "fn", c);
            const bool is_rej = vm.to_boolean(vm.get_prop(Value(c2.closure_obj), "isReject", c));
            const Value orig = c2.arg(0);
            Value fin_ret = vm.call(fn, {}, {}, c);
            if (c.kind == CompletionKind::kThrow) return c2.vm.rethrow(c);
            Value p = vm.promise_resolve_value(fin_ret);
            Object* st2 = vm.new_object(vm.builtins.object_proto);
            vm.define_own(st2, "orig", Property{orig});
            vm.define_own(st2, "isReject", Property{Value(is_rej)});
            Object* after = vm.new_native("finallyResume", [](CallContext& c3) -> Value {
                Completion cc;
                Value o = c3.vm.get_prop(Value(c3.closure_obj), "orig", cc);
                const bool rej = c3.vm.to_boolean(c3.vm.get_prop(Value(c3.closure_obj), "isReject", cc));
                if (rej) {
                    Object* rp = c3.vm.new_promise();
                    c3.vm.settle_promise(rp, false, o);
                    return Value(rp);
                }
                return o;
            }, 0, st2);
            return Value(vm.promise_then(p.as_object(), Value(after), {}));
        }, 1, st);
    };
    return Value(ctx.vm.promise_then(ctx.this_val.as_object(), Value(make_handler(false)),
                                     Value(make_handler(true))));
}

Value native_promise_resolve(CallContext& ctx) { return ctx.vm.promise_resolve_value(ctx.arg(0)); }

Value native_promise_reject(CallContext& ctx) {
    Object* p = ctx.vm.new_promise();
    ctx.vm.settle_promise(p, false, ctx.arg(0));
    return Value(p);
}

// Combinator state: { remaining, results, resolve, reject, mode, anyErrors }
Value native_combinator_element(CallContext& ctx) {
    Vm& vm = ctx.vm;
    Completion c;
    Object* st = ctx.closure_obj;
    const size_t idx = static_cast<size_t>(to_num(ctx, vm.get_prop(Value(st), "idx", c)));
    const int mode = static_cast<int>(to_num(ctx, vm.get_prop(Value(st), "mode", c)));
    const bool ok = vm.to_boolean(vm.get_prop(Value(st), "ok", c));
    Value resolve_fn = vm.get_prop(Value(st), "resolve", c);
    Value reject_fn = vm.get_prop(Value(st), "reject", c);
    Value results = vm.get_prop(Value(st), "results", c);

    if (mode == 0 && !ok) {  // all: first rejection rejects immediately
        vm.call(reject_fn, {}, {ctx.arg(0)}, c);
        return {};
    }
    if (mode == 2 && ok) {  // race: first settlement wins (ok or !ok handled uniformly)
        vm.call(resolve_fn, {}, {ctx.arg(0)}, c);
        return {};
    }
    if (mode == 3 && ok) {  // any: first fulfillment resolves
        vm.call(resolve_fn, {}, {ctx.arg(0)}, c);
        return {};
    }
    if (mode == 1) {  // allSettled: {status, value|reason}
        Object* rec = vm.new_object(vm.builtins.object_proto);
        vm.define_own(rec, "status", Property{vm.str(ok ? "fulfilled" : "rejected")});
        vm.define_own(rec, ok ? "value" : "reason", Property{ctx.arg(0)});
        put_index(ctx, results, idx, Value(rec));
    } else if (mode == 3) {
        put_index(ctx, results, idx, ctx.arg(0));
    } else {
        put_index(ctx, results, idx, ctx.arg(0));
    }
    Value counter = vm.get_prop(Value(st), "counter", c);
    double rem = to_num(ctx, vm.get_prop(counter, "remaining", c)) - 1.0;
    vm.set_prop(counter, "remaining", Value(rem), true, c);
    if (rem <= 0.0) {
        if (mode == 3) {
            Value agg = vm.make_error("AggregateError", "All promises were rejected");
            vm.set_prop(agg, "errors", results, true, c);
            vm.call(reject_fn, {}, {agg}, c);
        } else {
            vm.call(resolve_fn, {}, {results}, c);
        }
    }
    return {};
}

Value run_promise_combinator(CallContext& ctx, int mode) {
    Completion c;
    auto items = ctx.vm.iter_values(ctx.arg(0), c);
    if (!check(ctx.vm, c)) {
        Object* p = ctx.vm.new_promise();
        ctx.vm.settle_promise(p, false, ctx.vm.take_exception());
        return Value(p);
    }
    Object* cap = ctx.vm.new_promise();
    Object* resolve_fn = ctx.vm.make_promise_capability(cap, true);
    Object* reject_fn = ctx.vm.make_promise_capability(cap, false);
    if (items.empty()) {
        if (mode == 3) {
            Value agg = ctx.vm.make_error("AggregateError", "All promises were rejected");
            ctx.vm.set_prop(agg, "errors", Value(ctx.vm.new_array({})), true, c);
            ctx.vm.settle_promise(cap, false, agg);
        } else if (mode == 0 || mode == 1) {
            ctx.vm.settle_promise(cap, true, Value(ctx.vm.new_array({})));
        }
        return Value(cap);
    }
    Object* results = ctx.vm.new_array();
    for (size_t i = 0; i < items.size(); ++i) {
        if (mode == 3) put_index(ctx, Value(results), i, {});
    }
    Object* counter = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    ctx.vm.define_own(counter, "remaining", Property{Value(static_cast<double>(items.size()))});
    for (size_t i = 0; i < items.size(); ++i) {
        Value p = ctx.vm.promise_resolve_value(items[i]);
        if (mode == 2) {
            ctx.vm.perform_then(p.as_object(), Value(resolve_fn), Value(reject_fn), nullptr, nullptr, nullptr);
            continue;
        }
        for (int is_ok = 1; is_ok >= 0; --is_ok) {
            Object* st = ctx.vm.new_object(ctx.vm.builtins.object_proto);
            ctx.vm.define_own(st, "idx", Property{Value(static_cast<double>(i))});
            ctx.vm.define_own(st, "mode", Property{Value(static_cast<double>(mode))});
            ctx.vm.define_own(st, "ok", Property{Value(is_ok == 1)});
            ctx.vm.define_own(st, "counter", Property{Value(counter)});
            ctx.vm.define_own(st, "results", Property{Value(results)});
            ctx.vm.define_own(st, "resolve", Property{Value(resolve_fn)});
            ctx.vm.define_own(st, "reject", Property{Value(reject_fn)});
            Object* fn = ctx.vm.new_native("combinatorElement", native_combinator_element, 1, st);
            if (is_ok == 1) ctx.vm.perform_then(p.as_object(), Value(fn), {}, nullptr, nullptr, nullptr);
            else ctx.vm.perform_then(p.as_object(), {}, Value(fn), nullptr, nullptr, nullptr);
        }
    }
    return Value(cap);
}

Value native_promise_all(CallContext& ctx) { return run_promise_combinator(ctx, 0); }
Value native_promise_allSettled(CallContext& ctx) { return run_promise_combinator(ctx, 1); }
Value native_promise_race(CallContext& ctx) { return run_promise_combinator(ctx, 2); }
Value native_promise_any(CallContext& ctx) { return run_promise_combinator(ctx, 3); }


// ---- Set & Map (SameValueZero key equality, insertion order) ----

bool same_value_zero(Value a, Value b) {
    return a.strict_equals(b) || (a.is_number() && b.is_number() && std::isnan(a.as_number()) && std::isnan(b.as_number()));
}

SetData* require_set(CallContext& ctx) {
    if (ctx.this_val.is_object()) {
        if (auto* sd = ctx.this_val.as_object()->as_set()) return sd;
    }
    ctx.vm.raise("TypeError", "Set method called on incompatible receiver");
    return nullptr;
}

MapData* require_map(CallContext& ctx) {
    if (ctx.this_val.is_object()) {
        if (auto* md = ctx.this_val.as_object()->as_map()) return md;
    }
    ctx.vm.raise("TypeError", "Map method called on incompatible receiver");
    return nullptr;
}

Value native_set_ctor(CallContext& ctx) {
    Object* o = ctx.vm.new_object(ctx.vm.builtins.set_proto, ObjKind::kSet);
    o->class_name = "Set";
    o->data = SetData{};
    if (!ctx.arg(0).is_nullish()) {
        Completion c;
        auto items = ctx.vm.iter_values(ctx.arg(0), c);
        if (!check(ctx.vm, c)) return {};
        auto* sd = o->as_set();
        for (const auto& v : items) {
            bool found = false;
            for (size_t i = 0; i < sd->items.size(); ++i)
                if (sd->alive[i] && same_value_zero(sd->items[i], v)) { found = true; break; }
            if (!found) { sd->items.push_back(v); sd->alive.push_back(true); }
        }
    }
    return Value(o);
}

Value native_set_add(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    Value v = ctx.arg(0);
    if (v.is_number() && v.as_number() == 0.0) v = Value(0.0);  // canonicalize -0 -> +0
    for (size_t i = 0; i < sd->items.size(); ++i) {
        if (sd->alive[i] && same_value_zero(sd->items[i], v)) return ctx.this_val;
    }
    sd->items.push_back(v);
    sd->alive.push_back(true);
    return ctx.this_val;
}

Value native_set_has(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    for (size_t i = 0; i < sd->items.size(); ++i)
        if (sd->alive[i] && same_value_zero(sd->items[i], ctx.arg(0))) return Value(true);
    return Value(false);
}

Value native_set_delete(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    for (size_t i = 0; i < sd->items.size(); ++i) {
        if (sd->alive[i] && same_value_zero(sd->items[i], ctx.arg(0))) {
            sd->alive[i] = false;
            sd->items[i] = {};
            return Value(true);
        }
    }
    return Value(false);
}

Value native_set_clear(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (sd) { sd->items.clear(); sd->alive.clear(); }
    return {};
}

Value native_set_size(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    size_t n = 0;
    for (bool a : sd->alive) if (a) ++n;
    return Value(static_cast<double>(n));
}

Value native_set_values(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    std::vector<Value> vals;
    for (size_t i = 0; i < sd->items.size(); ++i) if (sd->alive[i]) vals.push_back(sd->items[i]);
    return Value(ctx.vm.make_array_iterator(std::move(vals), 0));
}

Value native_set_forEach(CallContext& ctx) {
    auto* sd = require_set(ctx);
    if (!sd) return {};
    if (!ctx.arg(0).is_object() || !ctx.arg(0).as_object()->callable())
        return ctx.vm.raise("TypeError", "callback must be a function");
    Completion c;
    for (size_t i = 0; i < sd->items.size(); ++i) {
        if (!sd->alive[i]) continue;
        ctx.vm.call(ctx.arg(0), ctx.arg(1), {sd->items[i], sd->items[i], ctx.this_val}, c);
        if (!check(ctx.vm, c)) return {};
    }
    return {};
}

Value native_map_ctor(CallContext& ctx) {
    Object* o = ctx.vm.new_object(ctx.vm.builtins.map_proto, ObjKind::kMap);
    o->class_name = "Map";
    o->data = MapData{};
    if (!ctx.arg(0).is_nullish()) {
        Completion c;
        auto items = ctx.vm.iter_values(ctx.arg(0), c);
        if (!check(ctx.vm, c)) return {};
        auto* md = o->as_map();
        for (const auto& entry : items) {
            if (!entry.is_object()) return ctx.vm.raise("TypeError", "Iterator value is not an entry object");
            Value k = ctx.vm.get_prop(entry, "0", c), v = ctx.vm.get_prop(entry, "1", c);
            if (k.is_number() && k.as_number() == 0.0) k = Value(0.0);
            bool updated = false;
            for (size_t i = 0; i < md->entries.size(); ++i) {
                if (md->alive[i] && same_value_zero(md->entries[i].first, k)) {
                    md->entries[i].second = v;
                    updated = true;
                    break;
                }
            }
            if (!updated) { md->entries.emplace_back(k, v); md->alive.push_back(true); }
        }
    }
    return Value(o);
}

Value native_map_set(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    Value k = ctx.arg(0);
    if (k.is_number() && k.as_number() == 0.0) k = Value(0.0);
    for (size_t i = 0; i < md->entries.size(); ++i) {
        if (md->alive[i] && same_value_zero(md->entries[i].first, k)) {
            md->entries[i].second = ctx.arg(1);
            return ctx.this_val;
        }
    }
    md->entries.emplace_back(k, ctx.arg(1));
    md->alive.push_back(true);
    return ctx.this_val;
}

Value native_map_get(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    for (size_t i = 0; i < md->entries.size(); ++i)
        if (md->alive[i] && same_value_zero(md->entries[i].first, ctx.arg(0))) return md->entries[i].second;
    return {};
}

Value native_map_has(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    for (size_t i = 0; i < md->entries.size(); ++i)
        if (md->alive[i] && same_value_zero(md->entries[i].first, ctx.arg(0))) return Value(true);
    return Value(false);
}

Value native_map_delete(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    for (size_t i = 0; i < md->entries.size(); ++i) {
        if (md->alive[i] && same_value_zero(md->entries[i].first, ctx.arg(0))) {
            md->alive[i] = false;
            md->entries[i] = {{}, {}};
            return Value(true);
        }
    }
    return Value(false);
}

Value native_map_clear(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (md) { md->entries.clear(); md->alive.clear(); }
    return {};
}

Value native_map_size(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    size_t n = 0;
    for (bool a : md->alive) if (a) ++n;
    return Value(static_cast<double>(n));
}

Value native_map_iter(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    const std::string& kind = ctx.callee->class_name;
    std::vector<Value> vals;
    for (size_t i = 0; i < md->entries.size(); ++i) {
        if (!md->alive[i]) continue;
        if (kind == "keys") vals.push_back(md->entries[i].first);
        else if (kind == "values") vals.push_back(md->entries[i].second);
        else vals.push_back(Value(ctx.vm.new_array({md->entries[i].first, md->entries[i].second})));
    }
    return Value(ctx.vm.make_array_iterator(std::move(vals), 0));
}

Value native_map_forEach(CallContext& ctx) {
    auto* md = require_map(ctx);
    if (!md) return {};
    if (!ctx.arg(0).is_object() || !ctx.arg(0).as_object()->callable())
        return ctx.vm.raise("TypeError", "callback must be a function");
    Completion c;
    for (size_t i = 0; i < md->entries.size(); ++i) {
        if (!md->alive[i]) continue;
        ctx.vm.call(ctx.arg(0), ctx.arg(1), {md->entries[i].second, md->entries[i].first, ctx.this_val}, c);
        if (!check(ctx.vm, c)) return {};
    }
    return {};
}

// ---- console & global utilities ----

Value native_console_log(CallContext& ctx) {
    std::string line;
    for (size_t i = 0; i < ctx.args.size(); ++i) {
        if (i) line.push_back(' ');
        const Value& v = ctx.args[i];
        if (v.is_string()) line += v.u.string->utf8;
        else line += to_str(ctx, v);
        if (ctx.vm.has_exception()) {
            ctx.vm.take_exception();
            line += "<unprintable>";
        }
    }
    const std::string level = ctx.callee ? ctx.callee->class_name : "log";
    if (ctx.vm.log_sink) ctx.vm.log_sink(level, line);
    return {};
}

Value native_parseInt(CallContext& ctx) {
    const std::string s0 = to_str(ctx, ctx.arg(0));
    const std::string_view s = util::trim_ascii_whitespace(s0);
    int radix = static_cast<int>(to_int(ctx, ctx.arg(1)));
    size_t i = 0;
    int sign = 1;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
        if (s[i] == '-') sign = -1;
        ++i;
    }
    if (radix != 0 && (radix < 2 || radix > 36)) return Value(std::numeric_limits<double>::quiet_NaN());
    if (radix == 0 || radix == 16) {
        if (i + 1 < s.size() && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
            i += 2;
            radix = 16;
        } else if (radix == 0) {
            radix = 10;
        }
    }
    double val = 0.0;
    size_t digits = 0;
    for (; i < s.size(); ++i) {
        const char ch = s[i];
        int d = -1;
        if (ch >= '0' && ch <= '9') d = ch - '0';
        else if (ch >= 'a' && ch <= 'z') d = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'Z') d = ch - 'A' + 10;
        if (d < 0 || d >= radix) break;
        val = val * radix + d;
        ++digits;
    }
    if (digits == 0) return Value(std::numeric_limits<double>::quiet_NaN());
    return Value(sign * val);
}

Value native_parseFloat(CallContext& ctx) {
    const std::string s0 = to_str(ctx, ctx.arg(0));
    const std::string_view s = util::trim_ascii_whitespace(s0);
    if (s.rfind("Infinity", 0) == 0 || s.rfind("+Infinity", 0) == 0)
        return Value(std::numeric_limits<double>::infinity());
    if (s.rfind("-Infinity", 0) == 0) return Value(-std::numeric_limits<double>::infinity());
    // Longest valid StrDecimalLiteral prefix.
    size_t i = 0;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    size_t digits = 0;
    while (i < s.size() && util::is_ascii_digit(s[i])) { ++i; ++digits; }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && util::is_ascii_digit(s[i])) { ++i; ++digits; }
    }
    if (digits == 0) return Value(std::numeric_limits<double>::quiet_NaN());
    const size_t mant_end = i;
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        size_t j = i + 1;
        if (j < s.size() && (s[j] == '+' || s[j] == '-')) ++j;
        size_t ed = 0;
        while (j < s.size() && util::is_ascii_digit(s[j])) { ++j; ++ed; }
        if (ed > 0) i = j;
        else i = mant_end;
    }
    return Value(std::strtod(std::string(s.substr(0, i)).c_str(), nullptr));
}

Value native_isNaN(CallContext& ctx) { return Value(std::isnan(to_num(ctx, ctx.arg(0)))); }
Value native_isFinite(CallContext& ctx) { return Value(std::isfinite(to_num(ctx, ctx.arg(0)))); }

bool is_uri_unescaped(unsigned char c, bool component) {
    if (util::is_ascii_alnum(static_cast<char>(c))) return true;
    if (c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' || c == '(' ||
        c == ')')
        return true;
    if (!component && (c == ';' || c == '/' || c == '?' || c == ':' || c == '@' || c == '&' || c == '=' ||
                       c == '+' || c == '$' || c == ',' || c == '#'))
        return true;
    return false;
}

Value encode_uri(CallContext& ctx, bool component) {
    const std::string s = to_str(ctx, ctx.arg(0));
    // Validate no lone surrogates.
    const std::u16string u = utf8_to_u16(s);
    for (size_t i = 0; i < u.size(); ++i) {
        if (u[i] >= 0xD800 && u[i] <= 0xDFFF) {
            const bool paired = u[i] <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF;
            if (!paired) return ctx.vm.raise("URIError", "URI malformed");
            ++i;
        }
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (is_uri_unescaped(c, component)) out.push_back(static_cast<char>(c));
        else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return ctx.vm.str_owned(std::move(out));
}

Value decode_uri(CallContext& ctx, bool component) {
    const std::string s = to_str(ctx, ctx.arg(0));
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out.push_back(s[i]);
            continue;
        }
        if (i + 2 >= s.size() || util::hex_value(s[i + 1]) < 0 || util::hex_value(s[i + 2]) < 0)
            return ctx.vm.raise("URIError", "URI malformed");
        const unsigned char b = static_cast<unsigned char>((util::hex_value(s[i + 1]) << 4) |
                                                           util::hex_value(s[i + 2]));
        if (b < 0x80) {
            if (!component && (b == '#' || b == '&' || b == '+' || b == '/' || b == ';' || b == '=' ||
                               b == '?' || b == ':' || b == '@' || b == '$' || b == ',')) {
                out.append(s, i, 3);
            } else {
                out.push_back(static_cast<char>(b));
            }
            i += 2;
        } else {
            const int need = (b & 0xE0) == 0xC0 ? 1 : (b & 0xF0) == 0xE0 ? 2 : (b & 0xF8) == 0xF0 ? 3 : -1;
            if (need < 0 || i + static_cast<size_t>(need + 1) * 3 > s.size())
                return ctx.vm.raise("URIError", "URI malformed");
            out.push_back(static_cast<char>(b));
            i += 2;
            for (int k = 0; k < need; ++k) {
                if (s[i + 1] != '%' || i + 2 >= s.size() || util::hex_value(s[i + 2]) < 0 ||
                    util::hex_value(s[i + 3]) < 0)
                    return ctx.vm.raise("URIError", "URI malformed");
                const unsigned char cb = static_cast<unsigned char>((util::hex_value(s[i + 2]) << 4) |
                                                                    util::hex_value(s[i + 3]));
                if ((cb & 0xC0) != 0x80) return ctx.vm.raise("URIError", "URI malformed");
                out.push_back(static_cast<char>(cb));
                i += 3;
            }
        }
    }
    return ctx.vm.str_owned(std::move(out));
}

Value native_encodeURIComponent(CallContext& ctx) { return encode_uri(ctx, true); }
Value native_encodeURI(CallContext& ctx) { return encode_uri(ctx, false); }
Value native_decodeURIComponent(CallContext& ctx) { return decode_uri(ctx, true); }
Value native_decodeURI(CallContext& ctx) { return decode_uri(ctx, false); }

Value native_eval(CallContext& ctx) {
    if (!ctx.arg(0).is_string()) return ctx.arg(0);
    EvalResult r = ctx.vm.execute(ctx.arg(0).u.string->utf8, "<eval>");
    if (!r.ok) return ctx.vm.rethrow(Completion::thrown(r.exception));
    return r.value;
}

}  // namespace

void install_builtins(Vm& vm) {
    auto& b = vm.builtins;

    // Object.prototype
    vm.define_method(b.object_proto, "toString", native_object_proto_toString, 0);
    vm.define_method(b.object_proto, "toLocaleString", native_object_proto_toString, 0);
    vm.define_method(b.object_proto, "valueOf", native_object_valueOf, 0);
    vm.define_method(b.object_proto, "hasOwnProperty", native_hasOwnProperty, 1);
    vm.define_method(b.object_proto, "propertyIsEnumerable", native_propertyIsEnumerable, 1);
    vm.define_method(b.object_proto, "isPrototypeOf", native_isPrototypeOf, 1);
    Object* pg = vm.new_native("get __proto__", native_proto_get, 0);
    Object* ps = vm.new_native("set __proto__", native_proto_set, 1);
    b.object_proto->props.set("__proto__", Property{{}, pg, ps, kConfigurable, true});

    // Object constructor
    b.object_ctor = vm.new_native("Object", native_object_ctor, 1, nullptr, true);
    vm.define_own(b.object_ctor, "prototype", Property{Value(b.object_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.object_proto, "constructor", Property{Value(b.object_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.object_ctor, "keys", native_object_keys, 1);
    vm.define_method(b.object_ctor, "values", native_object_values, 1);
    vm.define_method(b.object_ctor, "entries", native_object_entries, 1);
    vm.define_method(b.object_ctor, "fromEntries", native_object_fromEntries, 1);
    vm.define_method(b.object_ctor, "assign", native_object_assign, 2);
    vm.define_method(b.object_ctor, "create", native_object_create, 2);
    vm.define_method(b.object_ctor, "defineProperty", native_object_defineProperty, 3);
    vm.define_method(b.object_ctor, "defineProperties", native_object_defineProperties, 2);
    vm.define_method(b.object_ctor, "getOwnPropertyDescriptor", native_object_getOwnPropertyDescriptor, 2);
    vm.define_method(b.object_ctor, "getOwnPropertyNames", native_object_getOwnPropertyNames, 1);
    vm.define_method(b.object_ctor, "getPrototypeOf", native_object_getPrototypeOf, 1);
    vm.define_method(b.object_ctor, "setPrototypeOf", native_object_setPrototypeOf, 2);
    vm.define_method(b.object_ctor, "freeze", native_object_freeze, 1);
    vm.define_method(b.object_ctor, "isFrozen", native_object_isFrozen, 1);
    vm.define_method(b.object_ctor, "hasOwn", native_object_hasOwn, 2);
    vm.define_method(b.object_ctor, "is", native_object_is, 2);
    vm.set_global("Object", Value(b.object_ctor));

    // Function.prototype
    b.function_proto->prototype = b.object_proto;
    vm.define_method(b.function_proto, "call", native_function_call, 1);
    vm.define_method(b.function_proto, "apply", native_function_apply, 2);
    vm.define_method(b.function_proto, "bind", native_function_bind, 1);
    vm.define_method(b.function_proto, "toString", native_function_toString, 0);
    vm.define_own(b.function_proto, std::string(kSymHasInstance),
                  Property{Value(vm.new_native("[Symbol.hasInstance]", native_has_instance, 1)),
                           nullptr, nullptr, 0, false});
    b.function_ctor = vm.new_native("Function", native_function_call, 1, nullptr, true);
    vm.define_own(b.function_ctor, "prototype", Property{Value(b.function_proto), nullptr, nullptr, 0, false});
    vm.set_global("Function", Value(b.function_ctor));

    // Array
    b.array_proto->prototype = b.object_proto;
    vm.define_method(b.array_proto, "push", native_array_push, 1);
    vm.define_method(b.array_proto, "pop", native_array_pop, 0);
    vm.define_method(b.array_proto, "shift", native_array_shift, 0);
    vm.define_method(b.array_proto, "unshift", native_array_unshift, 1);
    vm.define_method(b.array_proto, "join", native_array_join, 1);
    vm.define_method(b.array_proto, "toString", native_array_toString, 0);
    vm.define_method(b.array_proto, "slice", native_array_slice, 2);
    vm.define_method(b.array_proto, "splice", native_array_splice, 2);
    vm.define_method(b.array_proto, "concat", native_array_concat, 1);
    vm.define_method(b.array_proto, "indexOf", native_array_indexOf, 1);
    vm.define_method(b.array_proto, "lastIndexOf", native_array_lastIndexOf, 1);
    Object* inc = vm.new_native("includes", native_array_indexOf, 1);
    vm.define_own(b.array_proto, "includes", Property{Value(inc), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.array_proto, "forEach", native_array_forEach, 1);
    vm.define_method(b.array_proto, "map", native_array_map, 1);
    vm.define_method(b.array_proto, "filter", native_array_filter, 1);
    vm.define_method(b.array_proto, "some", native_array_some, 1);
    vm.define_method(b.array_proto, "every", native_array_every, 1);
    vm.define_method(b.array_proto, "find", native_array_find, 1);
    vm.define_method(b.array_proto, "findIndex", native_array_findIndex, 1);
    vm.define_method(b.array_proto, "findLast", native_array_findLast, 1);
    vm.define_method(b.array_proto, "reduce", native_array_reduce, 1);
    vm.define_method(b.array_proto, "reduceRight", native_array_reduceRight, 1);
    vm.define_method(b.array_proto, "reverse", native_array_reverse, 0);
    vm.define_method(b.array_proto, "sort", native_array_sort, 1);
    vm.define_method(b.array_proto, "fill", native_array_fill, 1);
    vm.define_method(b.array_proto, "flat", native_array_flat, 0);
    Object* fm = vm.new_native("flatMap", native_array_flat, 1);
    vm.define_own(b.array_proto, "flatMap", Property{Value(fm), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.array_proto, "at", native_array_at, 1);
    vm.define_method(b.array_proto, "values", native_array_values, 0);
    vm.define_method(b.array_proto, "keys", native_array_keys, 0);
    vm.define_method(b.array_proto, "entries", native_array_entries, 0);
    Object* arr_iter = vm.new_native("[Symbol.iterator]", native_array_values, 0);
    vm.define_own(b.array_proto, std::string(kSymIterator),
                  Property{Value(arr_iter), nullptr, nullptr, kBuiltinAttrs, false});

    b.array_ctor = vm.new_native("Array", native_array_ctor, 1, nullptr, true);
    vm.define_own(b.array_ctor, "prototype", Property{Value(b.array_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.array_proto, "constructor", Property{Value(b.array_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.array_ctor, "isArray", native_array_isArray, 1);
    vm.define_method(b.array_ctor, "of", native_array_of, 0);
    vm.define_method(b.array_ctor, "from", native_array_from, 1);
    vm.set_global("Array", Value(b.array_ctor));

    // Errors
    vm.define_own(b.error_proto, "name", Property{vm.str("Error"), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(b.error_proto, "message", Property{vm.str(""), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.error_proto, "toString", native_error_toString, 0);
    for (const char* name : {"Error", "TypeError", "RangeError", "ReferenceError", "SyntaxError",
                             "URIError", "EvalError", "AggregateError"}) {
        Object* proto = b.error_proto;
        Object* ctor = vm.new_native(name, native_error_ctor, 1, nullptr, true);
        if (std::string_view(name) != "Error") {
            proto = vm.new_object(b.error_proto, ObjKind::kError);
            proto->data = ErrorData{name, ""};
            vm.define_own(proto, "name", Property{vm.str(name), nullptr, nullptr, kBuiltinAttrs, false});
            vm.define_own(proto, "message", Property{vm.str(""), nullptr, nullptr, kBuiltinAttrs, false});
            ctor->prototype = b.error_ctors["Error"];
        }
        vm.define_own(ctor, "prototype", Property{Value(proto), nullptr, nullptr, 0, false});
        vm.define_own(proto, "constructor", Property{Value(ctor), nullptr, nullptr, kBuiltinAttrs, false});
        b.error_ctors[name] = ctor;
        vm.set_global(name, Value(ctor));
    }

    // Promise
    vm.define_method(b.promise_proto, "then", native_promise_then, 2);
    vm.define_method(b.promise_proto, "catch", native_promise_catch, 1);
    vm.define_method(b.promise_proto, "finally", native_promise_finally, 1);
    b.promise_ctor = vm.new_native("Promise", native_promise_ctor, 1, nullptr, true);
    vm.define_own(b.promise_ctor, "prototype", Property{Value(b.promise_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.promise_proto, "constructor", Property{Value(b.promise_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_method(b.promise_ctor, "resolve", native_promise_resolve, 1);
    vm.define_method(b.promise_ctor, "reject", native_promise_reject, 1);
    vm.define_method(b.promise_ctor, "all", native_promise_all, 1);
    vm.define_method(b.promise_ctor, "allSettled", native_promise_allSettled, 1);
    vm.define_method(b.promise_ctor, "race", native_promise_race, 1);
    vm.define_method(b.promise_ctor, "any", native_promise_any, 1);
    vm.set_global("Promise", Value(b.promise_ctor));

    // Set & Map
    b.set_proto = vm.new_object(b.object_proto);
    b.set_proto->class_name = "Set";
    vm.define_method(b.set_proto, "add", native_set_add, 1);
    vm.define_method(b.set_proto, "has", native_set_has, 1);
    vm.define_method(b.set_proto, "delete", native_set_delete, 1);
    vm.define_method(b.set_proto, "clear", native_set_clear, 0);
    vm.define_method(b.set_proto, "forEach", native_set_forEach, 1);
    Object* sv = vm.new_native("values", native_set_values, 0);
    vm.define_own(b.set_proto, "values", Property{Value(sv), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(b.set_proto, "keys", Property{Value(sv), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(b.set_proto, std::string(kSymIterator), Property{Value(sv), nullptr, nullptr, kBuiltinAttrs, false});
    b.set_proto->props.set("size", Property{{}, vm.new_native("get size", native_set_size, 0), nullptr, kConfigurable, true});
    Object* set_ctor = vm.new_native("Set", native_set_ctor, 0, nullptr, true);
    vm.define_own(set_ctor, "prototype", Property{Value(b.set_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.set_proto, "constructor", Property{Value(set_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.set_global("Set", Value(set_ctor));

    b.map_proto = vm.new_object(b.object_proto);
    b.map_proto->class_name = "Map";
    vm.define_method(b.map_proto, "set", native_map_set, 2);
    vm.define_method(b.map_proto, "get", native_map_get, 1);
    vm.define_method(b.map_proto, "has", native_map_has, 1);
    vm.define_method(b.map_proto, "delete", native_map_delete, 1);
    vm.define_method(b.map_proto, "clear", native_map_clear, 0);
    vm.define_method(b.map_proto, "forEach", native_map_forEach, 1);
    for (const char* m : {"keys", "values", "entries"})
        vm.define_own(b.map_proto, m, Property{Value(vm.new_native(m, native_map_iter, 0)), nullptr, nullptr, kBuiltinAttrs, false});
    vm.define_own(b.map_proto, std::string(kSymIterator),
                  Property{Value(vm.new_native("entries", native_map_iter, 0)), nullptr, nullptr, kBuiltinAttrs, false});
    b.map_proto->props.set("size", Property{{}, vm.new_native("get size", native_map_size, 0), nullptr, kConfigurable, true});
    Object* map_ctor = vm.new_native("Map", native_map_ctor, 0, nullptr, true);
    vm.define_own(map_ctor, "prototype", Property{Value(b.map_proto), nullptr, nullptr, 0, false});
    vm.define_own(b.map_proto, "constructor", Property{Value(map_ctor), nullptr, nullptr, kBuiltinAttrs, false});
    vm.set_global("Map", Value(map_ctor));

    // console
    Object* con = vm.new_object(b.object_proto);
    con->class_name = "console";
    for (const char* lvl : {"log", "info", "warn", "error", "debug"}) {
        vm.define_own(con, lvl, Property{Value(vm.new_native(lvl, native_console_log, 0)), nullptr,
                                         nullptr, kBuiltinAttrs, false});
    }
    vm.set_global("console", Value(con));

    // Global functions & constants
    vm.set_global("parseInt", Value(vm.new_native("parseInt", native_parseInt, 2)));
    vm.set_global("parseFloat", Value(vm.new_native("parseFloat", native_parseFloat, 1)));
    vm.set_global("isNaN", Value(vm.new_native("isNaN", native_isNaN, 1)));
    vm.set_global("isFinite", Value(vm.new_native("isFinite", native_isFinite, 1)));
    vm.set_global("encodeURIComponent", Value(vm.new_native("encodeURIComponent", native_encodeURIComponent, 1)));
    vm.set_global("encodeURI", Value(vm.new_native("encodeURI", native_encodeURI, 1)));
    vm.set_global("decodeURIComponent", Value(vm.new_native("decodeURIComponent", native_decodeURIComponent, 1)));
    vm.set_global("decodeURI", Value(vm.new_native("decodeURI", native_decodeURI, 1)));
    vm.set_global("eval", Value(vm.new_native("eval", native_eval, 1)));
    vm.define_own(vm.global_object(), "undefined", Property{{}, nullptr, nullptr, 0, false});
    vm.define_own(vm.global_object(), "NaN",
                  Property{Value(std::numeric_limits<double>::quiet_NaN()), nullptr, nullptr, 0, false});
    vm.define_own(vm.global_object(), "Infinity",
                  Property{Value(std::numeric_limits<double>::infinity()), nullptr, nullptr, 0, false});
    vm.define_own(vm.global_object(), "globalThis",
                  Property{Value(vm.global_object()), nullptr, nullptr, kBuiltinAttrs, false});

    install_builtins_part2(vm);
}

}  // namespace toy::js

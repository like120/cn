#include "toy/js/vm.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <sstream>

#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::js {

// Defined in src/js/interp.cpp.
Completion interpret_call(Vm& vm, Object* fn, Value this_val, const std::vector<Value>& args,
                          Value new_target, bool is_construct);
Completion interpret_program(Vm& vm, const Node* program, EnvObj* env);

namespace {

constexpr std::string_view kSymIterator = "\x01Symbol.iterator";
constexpr std::string_view kSymToPrimitive = "\x01Symbol.toPrimitive";

std::string_view trim_js_whitespace(std::string_view s) {
    // ECMAScript WhiteSpace + LineTerminator (incl. Unicode Zs & FEFF).
    auto is_uni_ws = [](std::string_view t, size_t& len) -> bool {
        if (t.empty()) return false;
        const auto c = static_cast<unsigned char>(t[0]);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
            len = 1;
            return true;
        }
        if (c == 0xC2 && t.size() >= 2 && static_cast<unsigned char>(t[1]) == 0xA0) {
            len = 2;
            return true;  // NBSP
        }
        if (c == 0xEF && t.size() >= 3 && static_cast<unsigned char>(t[1]) == 0xBB &&
            static_cast<unsigned char>(t[2]) == 0xBF) {
            len = 3;
            return true;  // FEFF
        }
        if (c == 0xE1 && t.size() >= 3 && static_cast<unsigned char>(t[1]) == 0x9A &&
            static_cast<unsigned char>(t[2]) == 0x80) {
            len = 3;
            return true;  // OGHAM
        }
        if (c == 0xE2 && t.size() >= 3) {
            const auto b1 = static_cast<unsigned char>(t[1]);
            const auto b2 = static_cast<unsigned char>(t[2]);
            if ((b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xA8 || b2 == 0xA9 ||
                                b2 == 0xAF)) ||
                (b1 == 0x81 && b2 == 0x9F)) {
                len = 3;
                return true;
            }
        }
        if (c == 0xE3 && t.size() >= 3 && static_cast<unsigned char>(t[1]) == 0x80 &&
            static_cast<unsigned char>(t[2]) == 0x80) {
            len = 3;
            return true;  // IDEOGRAPHIC SPACE
        }
        return false;
    };
    size_t start = 0, ws = 0;
    while (start < s.size() && is_uni_ws(s.substr(start), ws)) start += ws;
    size_t end = start;
    size_t last_non_ws_end = start;
    while (end < s.size()) {
        if (is_uni_ws(s.substr(end), ws)) {
            end += ws;
        } else {
            ++end;
            last_non_ws_end = end;
        }
    }
    return s.substr(start, last_non_ws_end - start);
}

double parse_js_number_string(std::string_view raw) {
    const std::string_view s = trim_js_whitespace(raw);
    if (s.empty()) return 0.0;
    if (s == "Infinity" || s == "+Infinity") return std::numeric_limits<double>::infinity();
    if (s == "-Infinity") return -std::numeric_limits<double>::infinity();
    if (s.size() > 2 && s[0] == '0' &&
        (s[1] == 'x' || s[1] == 'X' || s[1] == 'b' || s[1] == 'B' || s[1] == 'o' || s[1] == 'O')) {
        const int base = (s[1] == 'x' || s[1] == 'X') ? 16 : ((s[1] == 'b' || s[1] == 'B') ? 2 : 8);
        double v = 0.0;
        for (size_t i = 2; i < s.size(); ++i) {
            const int d = util::hex_value(s[i]);
            if (d < 0 || d >= base) return std::numeric_limits<double>::quiet_NaN();
            v = v * base + d;
        }
        return v;
    }
    // Reject C-locale hex floats ("0x1p3" handled above) and inf/nan spellings other than Infinity.
    std::string buf(s);
    if (buf.find_first_of("nNiIxX") != std::string::npos) return std::numeric_limits<double>::quiet_NaN();
    char* endp = nullptr;
    const double d = std::strtod(buf.c_str(), &endp);
    if (endp != buf.c_str() + buf.size()) return std::numeric_limits<double>::quiet_NaN();
    return d;
}

Value native_empty(CallContext&) { return {}; }

Value native_array_iterator_next(CallContext& ctx) {
    Object* self = ctx.this_val.is_object() ? ctx.this_val.as_object() : nullptr;
    auto* it = self ? self->as_iterator() : nullptr;
    Object* result = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    if (!it || it->pos >= it->items.size()) {
        ctx.vm.define_own(result, "value", Property{{}, nullptr, nullptr, kDefaultAttrs, false});
        ctx.vm.define_own(result, "done", Property{Value(true), nullptr, nullptr, kDefaultAttrs, false});
        return Value(result);
    }
    const size_t idx = it->pos++;
    Value val = it->items[idx];
    if (it->kind == 1) val = Value(static_cast<double>(idx));
    else if (it->kind == 2) val = Value(ctx.vm.new_array({Value(static_cast<double>(idx)), val}));
    ctx.vm.define_own(result, "value", Property{val, nullptr, nullptr, kDefaultAttrs, false});
    ctx.vm.define_own(result, "done", Property{Value(false), nullptr, nullptr, kDefaultAttrs, false});
    return Value(result);
}

Value native_job_invoke(CallContext& ctx) {
    // Job closure layout: slot "fn" (callable or undefined), "this", "args" (array).
    if (!ctx.closure_obj) return {};
    Completion c;
    Value fn = ctx.vm.get_prop(Value(ctx.closure_obj), "fn", c);
    if (c.kind == CompletionKind::kThrow || !fn.is_object() || !fn.as_object()->callable()) {
        return {};
    }
    Value this_v = ctx.vm.get_prop(Value(ctx.closure_obj), "this", c);
    Value args_arr = ctx.vm.get_prop(Value(ctx.closure_obj), "args", c);
    std::vector<Value> args;
    if (auto* ad = args_arr.is_object() ? args_arr.as_object()->as_array() : nullptr) {
        args = ad->elems;
    }
    Value r = ctx.vm.call(fn, this_v, args, c);
    if (c.kind == CompletionKind::kThrow) {
        ctx.vm.throw_error("Error", ctx.vm.format_exception(c.value));
    }
    return r;
}

// Promise capability (resolve / reject). Closure slots: "promise", "done" (bool).
Value native_promise_capability(CallContext& ctx) {
    Vm& vm = ctx.vm;
    if (!ctx.closure_obj) return {};
    Completion c;
    Value done_v = vm.get_prop(Value(ctx.closure_obj), "done", c);
    if (vm.to_boolean(done_v)) return {};
    vm.set_prop(Value(ctx.closure_obj), "done", Value(true), true, c);
    Value pv = vm.get_prop(Value(ctx.closure_obj), "promise", c);
    Object* promise = pv.is_object() ? pv.as_object() : nullptr;
    if (!promise || !promise->as_promise()) return {};
    const bool is_resolve = ctx.callee && ctx.callee->class_name == "PromiseResolve";
    Value value = ctx.arg(0);
    if (!is_resolve) {
        vm.settle_promise(promise, false, value);
        return {};
    }
    if (value.is_object() && value.as_object() == promise) {
        Completion err = vm.throw_error("TypeError", "Chaining cycle detected for promise");
        vm.settle_promise(promise, false, err.value);
        return {};
    }
    if (value.is_object()) {
        Value then = vm.get_prop(value, "then", c);
        if (c.kind == CompletionKind::kThrow) {
            vm.settle_promise(promise, false, c.value);
            return {};
        }
        if (then.is_object() && then.as_object()->callable()) {
            // PromiseResolveThenableJob: invoke then(resolveFn, rejectFn) asynchronously.
            Object* job_env = vm.new_object(vm.builtins.object_proto);
            Object* res_fn = vm.make_promise_capability(promise, true);
            Object* rej_fn = vm.make_promise_capability(promise, false);
            vm.define_own(job_env, "fn", Property{then, nullptr, nullptr, kDefaultAttrs, false});
            vm.define_own(job_env, "this", Property{value, nullptr, nullptr, kDefaultAttrs, false});
            vm.define_own(job_env, "args",
                          Property{Value(vm.new_array({Value(res_fn), Value(rej_fn)})), nullptr,
                                   nullptr, kDefaultAttrs, false});
            vm.enqueue_job(job_env, native_job_invoke, "PromiseResolveThenableJob");
            return {};
        }
    }
    vm.settle_promise(promise, true, value);
    return {};
}

// Reaction job. Closure slots: "handler", "result", "fulfilled", "resolve", "reject".
Value native_reaction_job(CallContext& ctx) {
    Vm& vm = ctx.vm;
    if (!ctx.closure_obj) return {};
    Completion c;
    Value handler = vm.get_prop(Value(ctx.closure_obj), "handler", c);
    Value result = vm.get_prop(Value(ctx.closure_obj), "result", c);
    const bool fulfilled = vm.to_boolean(vm.get_prop(Value(ctx.closure_obj), "fulfilled", c));
    Value resolve_fn = vm.get_prop(Value(ctx.closure_obj), "resolve", c);
    Value reject_fn = vm.get_prop(Value(ctx.closure_obj), "reject", c);

    if (!handler.is_object() || !handler.as_object()->callable()) {
        Value next_cap = fulfilled ? resolve_fn : reject_fn;
        if (next_cap.is_object() && next_cap.as_object()->callable()) {
            vm.call(next_cap, {}, {result}, c);
        }
        return {};
    }
    Value ret = vm.call(handler, {}, {result}, c);
    Completion c2;
    if (c.kind == CompletionKind::kThrow) {
        if (reject_fn.is_object() && reject_fn.as_object()->callable())
            vm.call(reject_fn, {}, {c.value}, c2);
        else
            vm.rethrow(c);  // no downstream promise: surface as unhandled rejection
    } else if (resolve_fn.is_object() && resolve_fn.as_object()->callable()) {
        vm.call(resolve_fn, {}, {ret}, c2);
    }
    return {};
}

// `__toyAwait(value, continuation)` emitted by async CPS lowering.
Value native_toy_await(CallContext& ctx) {
    Vm& vm = ctx.vm;
    Value awaited = vm.promise_resolve_value(ctx.arg(0));
    Value k = ctx.arg(1);
    if (!k.is_object() || !k.as_object()->callable())
        return vm.raise("TypeError", "__toyAwait requires a continuation function");

    // __resolve__ / __reject__ live in the enclosing async function's lexical environment.
    Value resolve_fn, reject_fn;
    if (auto* fd = k.as_object()->as_function()) {
        for (EnvObj* e = fd->env; e; e = e->parent) {
            if (resolve_fn.is_undefined()) {
                if (auto it = e->vars.find("__resolve__"); it != e->vars.end()) resolve_fn = it->second.value;
            }
            if (reject_fn.is_undefined()) {
                if (auto it = e->vars.find("__reject__"); it != e->vars.end()) reject_fn = it->second.value;
            }
            if (!resolve_fn.is_undefined() && !reject_fn.is_undefined()) break;
        }
    }

    Object* rec = vm.new_object(vm.builtins.object_proto);
    vm.define_own(rec, "k", Property{k, nullptr, nullptr, kDefaultAttrs, false});
    vm.define_own(rec, "resolve", Property{resolve_fn, nullptr, nullptr, kDefaultAttrs, false});
    vm.define_own(rec, "reject", Property{reject_fn, nullptr, nullptr, kDefaultAttrs, false});

    Object* handlers[2] = {nullptr, nullptr};
    for (int is_err = 0; is_err <= 1; ++is_err) {
        Object* slot = vm.new_object(vm.builtins.object_proto);
        vm.define_own(slot, "rec", Property{Value(rec), nullptr, nullptr, kDefaultAttrs, false});
        vm.define_own(slot, "isErr", Property{Value(is_err == 1), nullptr, nullptr, kDefaultAttrs, false});
        Object* handler = vm.new_native(is_err ? "awaitRejected" : "awaitFulfilled",
            [](CallContext& c2) -> Value {
                Vm& vm2 = c2.vm;
                Completion cc;
                Value rec_v = vm2.get_prop(Value(c2.closure_obj), "rec", cc);
                const bool err_path = vm2.to_boolean(vm2.get_prop(Value(c2.closure_obj), "isErr", cc));
                Value k2 = vm2.get_prop(rec_v, "k", cc);
                Value rej = vm2.get_prop(rec_v, "reject", cc);
                Value res = vm2.get_prop(rec_v, "resolve", cc);
                Value r = vm2.call(k2, {}, {c2.arg(0), Value(err_path)}, cc);
                if (cc.kind == CompletionKind::kThrow) {
                    if (rej.is_object()) {
                        Completion c3;
                        vm2.call(rej, {}, {cc.value}, c3);
                    } else {
                        return vm2.rethrow(cc);
                    }
                } else if (!(r.is_object() && r.as_object() == vm2.suspended_sentinel())) {
                    if (res.is_object()) {
                        Completion c3;
                        vm2.call(res, {}, {Value()}, c3);
                    }
                }
                return {};
            }, 1, slot);
        handlers[is_err] = handler;
    }
    vm.perform_then(awaited.as_object(), Value(handlers[0]), Value(handlers[1]), nullptr, nullptr, nullptr);
    return Value(vm.suspended_sentinel());
}

Value native_iter_values(CallContext& ctx) {
    Completion c;
    auto vals = ctx.vm.iter_values(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return {};
    return Value(ctx.vm.new_array(std::move(vals)));
}

Value native_iter_keys(CallContext& ctx) {
    Completion c;
    auto vals = ctx.vm.iter_keys(ctx.arg(0), c);
    if (c.kind == CompletionKind::kThrow) return {};
    return Value(ctx.vm.new_array(std::move(vals)));
}

Value native_set_timeout(CallContext& ctx) {
    Completion c;
    double delay = ctx.arg(1).is_undefined() ? 0.0 : ctx.vm.to_number(ctx.arg(1), c);
    if (c.kind == CompletionKind::kThrow) return {};
    if (std::isnan(delay) || delay < 0) delay = 0;
    std::vector<Value> rest;
    if (ctx.args.size() > 2) rest.assign(ctx.args.begin() + 2, ctx.args.end());
    return Value(static_cast<double>(
        ctx.vm.set_timer(ctx.arg(0), delay, std::move(rest), ctx.callee->class_name == "setInterval")));
}

Value native_clear_timeout(CallContext& ctx) {
    Completion c;
    const double id = ctx.vm.to_number(ctx.arg(0), c);
    if (std::isfinite(id) && id >= 0) ctx.vm.clear_timer(static_cast<uint32_t>(id));
    return {};
}

Value native_queue_microtask(CallContext& ctx) {
    Value fn = ctx.arg(0);
    if (!fn.is_object() || !fn.as_object()->callable()) {
        return ctx.vm.raise("TypeError", "queueMicrotask callback must be a function");
    }
    Object* env = ctx.vm.new_object(ctx.vm.builtins.object_proto);
    ctx.vm.define_own(env, "fn", Property{fn, nullptr, nullptr, kDefaultAttrs, false});
    ctx.vm.define_own(env, "this", Property{{}, nullptr, nullptr, kDefaultAttrs, false});
    ctx.vm.define_own(env, "args",
                      Property{Value(ctx.vm.new_array({})), nullptr, nullptr, kDefaultAttrs, false});
    ctx.vm.enqueue_job(env, native_job_invoke, "queueMicrotask");
    return {};
}

}  // namespace

Vm::Vm(VmLimits limits) : limits_(limits) {
    next_gc_bytes_ = limits_.gc_threshold_bytes;
    rng_state_ = limits_.rng_seed ? limits_.rng_seed : 1;
    global_object_ = new_object(nullptr);
    global_object_->class_name = "global";
    global_env_ = new_env(nullptr, true);
    global_env_->this_value = Value(global_object_);
    global_env_->has_this = true;
    suspended_sentinel_ = new_object(nullptr);
    install_intrinsics();
    install_builtins(*this);
    install_toy_helpers();
}

Vm::~Vm() = default;

Object* Vm::new_object(Object* proto, ObjKind kind) {
    auto o = std::make_unique<Object>();
    o->kind = kind;
    o->prototype = proto;
    Object* raw = o.get();
    allocated_bytes_ += sizeof(Object) + 64;
    objects_.push_back(std::move(o));
    return raw;
}

Object* Vm::new_array(std::vector<Value> elems) {
    Object* o = new_object(builtins.array_proto, ObjKind::kArray);
    ArrayData ad;
    ad.present.assign(elems.size(), true);
    ad.elems = std::move(elems);
    o->data = std::move(ad);
    allocated_bytes_ += elems.size() * 9;
    return o;
}

GcString* Vm::new_string(std::string utf8) {
    auto s = std::make_unique<GcString>();
    allocated_bytes_ += sizeof(GcString) + utf8.size();
    s->utf8 = std::move(utf8);
    GcString* raw = s.get();
    strings_.push_back(std::move(s));
    return raw;
}

GcString* Vm::intern(std::string_view utf8) {
    if (auto it = interned_.find(utf8); it != interned_.end()) return it->second;
    GcString* s = new_string(std::string(utf8));
    interned_.emplace(s->utf8, s);
    return s;
}

EnvObj* Vm::new_env(EnvObj* parent, bool function_scope) {
    auto e = std::make_unique<EnvObj>();
    e->parent = parent;
    e->function_scope = function_scope;
    EnvObj* raw = e.get();
    allocated_bytes_ += sizeof(EnvObj) + 64;
    envs_.push_back(std::move(e));
    return raw;
}

Object* Vm::new_native(std::string name, NativeFn fn, int length, Object* closure,
                       bool constructable) {
    Object* o = new_object(builtins.function_proto, ObjKind::kNativeFunction);
    o->class_name = std::move(name);
    o->data = NativeData{fn, closure, length, constructable};
    define_own(o, "name", Property{str(o->class_name), nullptr, nullptr, kConfigurable, false});
    define_own(o, "length", Property{Value(static_cast<double>(length)), nullptr, nullptr,
                                     kConfigurable, false});
    return o;
}

Object* Vm::make_function(const Node* node, EnvObj* env, Value lexical_this, bool has_lexical_this) {
    Object* o = new_object(builtins.function_proto, ObjKind::kFunction);
    const std::string name = !node->text.empty() ? node->text : node->aux;
    o->class_name = name;
    o->data = FunctionData{node, env, lexical_this, has_lexical_this, node->flag, node->flag2};
    define_own(o, "name", Property{str(name), nullptr, nullptr, kConfigurable, false});
    define_own(o, "length",
               Property{Value(static_cast<double>(node->list.size())), nullptr, nullptr,
                        kConfigurable, false});
    if (!node->flag2) {
        Object* proto = new_object(builtins.object_proto);
        define_own(proto, "constructor", Property{Value(o), nullptr, nullptr, kBuiltinAttrs, false});
        define_own(o, "prototype",
                   Property{Value(proto), nullptr, nullptr, kWritable, false});
    }
    return o;
}

void Vm::retain_arena(AstArena arena) {
    allocated_bytes_ += arena.size() * sizeof(Node);
    arenas_.push_back(std::make_shared<AstArena>(std::move(arena)));
}

void Vm::set_global(std::string_view name, Value v, bool deletable) {
    const uint8_t attrs = static_cast<uint8_t>(kDefaultAttrs & (deletable ? ~0 : ~kConfigurable));
    global_object_->props.set(std::string(name), Property{v, nullptr, nullptr, attrs, false});
    global_env_->vars[std::string(name)] = EnvObj::Binding{v, false, true, deletable};
}

std::optional<Value> Vm::get_global(std::string_view name) const {
    if (const Property* p = global_object_->props.find(name)) return p->value;
    return std::nullopt;
}

void Vm::mark_header(GcHeader* h, std::vector<GcHeader*>& worklist) {
    if (h && h->mark_epoch != mark_epoch_) {
        h->mark_epoch = mark_epoch_;
        worklist.push_back(h);
    }
}

void Vm::mark_value(const Value& v, std::vector<GcHeader*>& worklist) {
    if (v.is_object()) mark_header(reinterpret_cast<GcHeader*>(v.as_object()), worklist);
    else if (v.is_string()) mark_header(v.u.string, worklist);
}

void Vm::trace_env(EnvObj* e, std::vector<GcHeader*>& worklist) {
    mark_header(e->parent, worklist);
    mark_header(e->with_object, worklist);
    mark_value(e->this_value, worklist);
    for (const auto& [k, b] : e->vars) mark_value(b.value, worklist);
}

void Vm::trace_object(Object* o, std::vector<GcHeader*>& worklist) {
    mark_header(o->prototype, worklist);
    for (const auto& s : o->props.slots()) {
        mark_value(s.prop.value, worklist);
        mark_header(s.prop.getter, worklist);
        mark_header(s.prop.setter, worklist);
    }
    if (auto* ad = o->as_array()) {
        for (const auto& v : ad->elems) mark_value(v, worklist);
    } else if (auto* fd = std::get_if<FunctionData>(&o->data)) {
        mark_header(fd->env, worklist);
        mark_value(fd->lexical_this, worklist);
    } else if (auto* nd = std::get_if<NativeData>(&o->data)) {
        mark_header(nd->closure_obj, worklist);
    } else if (auto* bd = o->as_bound()) {
        mark_value(bd->target, worklist);
        mark_value(bd->bound_this, worklist);
        for (const auto& v : bd->bound_args) mark_value(v, worklist);
    } else if (auto* pd = o->as_promise()) {
        mark_value(pd->result, worklist);
        for (const auto& r : pd->reactions) {
            mark_value(r.on_fulfilled, worklist);
            mark_value(r.on_rejected, worklist);
            mark_header(r.next_promise, worklist);
            mark_header(r.next_resolve, worklist);
            mark_header(r.next_reject, worklist);
        }
    } else if (auto* bx = std::get_if<BoxedData>(&o->data)) {
        mark_value(bx->primitive, worklist);
    } else if (auto* it = o->as_iterator()) {
        mark_value(it->target, worklist);
        for (const auto& v : it->items) mark_value(v, worklist);
    } else if (auto* sd = o->as_set()) {
        for (size_t i = 0; i < sd->items.size(); ++i)
            if (sd->alive[i]) mark_value(sd->items[i], worklist);
    } else if (auto* md = o->as_map()) {
        for (size_t i = 0; i < md->entries.size(); ++i) {
            if (!md->alive[i]) continue;
            mark_value(md->entries[i].first, worklist);
            mark_value(md->entries[i].second, worklist);
        }
    }
}

void Vm::collect_garbage() {
    if (depth_ > 0) {
        next_gc_bytes_ = allocated_bytes_ + limits_.gc_threshold_bytes;
        return;
    }
    profile::ScopedTimer timer(&profile::PipelineProfile::gc_ms);
    const auto gc_t0 = profile::Clock::now();
    ++mark_epoch_;
    ++gc_cycles_;
    auto& worklist = gc_worklist_;
    worklist.clear();
    worklist.reserve(objects_.size() / 4 + 256);
    mark_header(global_object_, worklist);
    mark_header(global_env_, worklist);
    mark_header(suspended_sentinel_, worklist);
    for (Object* o : extra_roots_) mark_header(o, worklist);
    for (EnvObj* e : extra_env_roots_) mark_header(e, worklist);
    auto mark_b = [&](Object* o) { mark_header(o, worklist); };
    mark_b(builtins.object_proto);
    mark_b(builtins.function_proto);
    mark_b(builtins.array_proto);
    mark_b(builtins.string_proto);
    mark_b(builtins.number_proto);
    mark_b(builtins.boolean_proto);
    mark_b(builtins.error_proto);
    mark_b(builtins.promise_proto);
    mark_b(builtins.regexp_proto);
    mark_b(builtins.iterator_proto);
    mark_b(builtins.array_iterator_proto);
    mark_b(builtins.set_proto);
    mark_b(builtins.map_proto);
    mark_b(builtins.object_ctor);
    mark_b(builtins.array_ctor);
    mark_b(builtins.function_ctor);
    mark_b(builtins.promise_ctor);
    mark_b(builtins.string_ctor);
    mark_b(builtins.regexp_ctor);
    for (const auto& [k, v] : builtins.error_ctors) mark_b(v);
    for (const auto& j : microtasks_) mark_header(j.closure, worklist);
    for (const auto& t : timers_) {
        if (t.cancelled) continue;
        mark_value(t.callback, worklist);
        for (const auto& a : t.args) mark_value(a, worklist);
    }
    if (pending_exception_) mark_value(*pending_exception_, worklist);

    // Iterative graph traversal (no recursion depth limit on deep object graphs).
    while (!worklist.empty()) {
        GcHeader* h = worklist.back();
        worklist.pop_back();
        if (h->gc_tag == GcTag::kObject) trace_object(reinterpret_cast<Object*>(h), worklist);
        else if (h->gc_tag == GcTag::kEnv) trace_env(reinterpret_cast<EnvObj*>(h), worklist);
        // GcString has no outgoing GC edges.
    }

    for (auto it = interned_.begin(); it != interned_.end();) {
        if (it->second->mark_epoch != mark_epoch_) it = interned_.erase(it);
        else ++it;
    }
    auto dead = [this](const GcHeader* h) { return h->mark_epoch != mark_epoch_; };
    std::erase_if(objects_, [&](const auto& p) { return dead(p.get()); });
    std::erase_if(envs_, [&](const auto& p) { return dead(p.get()); });
    std::erase_if(strings_, [&](const auto& p) { return dead(p.get()); });

    allocated_bytes_ = arenas_.size() * 4096;
    for (const auto& a : arenas_) allocated_bytes_ += a->size() * sizeof(Node);
    for (const auto& o : objects_) allocated_bytes_ += sizeof(Object) + o->props.size() * 48;
    for (const auto& e : envs_) allocated_bytes_ += sizeof(EnvObj) + e->vars.size() * 48;
    for (const auto& s : strings_) allocated_bytes_ += sizeof(GcString) + s->utf8.size();
    next_gc_bytes_ = std::max(limits_.gc_threshold_bytes, allocated_bytes_ * 2);
    gc_last_pause_ms_ = profile::ms_since(gc_t0);
    gc_total_pause_ms_ += gc_last_pause_ms_;
    if (gc_last_pause_ms_ > gc_max_pause_ms_) gc_max_pause_ms_ = gc_last_pause_ms_;
    if (auto* p = profile::active()) {
        p->gc_cycles = gc_cycles_;
        if (gc_last_pause_ms_ > p->gc_max_pause_ms) p->gc_max_pause_ms = gc_last_pause_ms_;
    }
}

bool Vm::consume_step() {
    if (++steps_used_ > limits_.max_steps) {
        if (!pending_exception_) {
            throw_error("RangeError", "script execution fuel exhausted (infinite loop guard)");
        }
        return false;
    }
    return true;
}

double Vm::next_random() {
    // xorshift64* PRNG — deterministic per Vm seed for reproducible demos/tests.
    uint64_t x = rng_state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state_ = x;
    const uint64_t r = x * 0x2545F4914F6CDD1Dull;
    return static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
}

// ---- Conversions ----

bool Vm::to_boolean(Value v) const {
    switch (v.tag) {
        case ValueTag::kUndefined:
        case ValueTag::kNull:
            return false;
        case ValueTag::kBool:
            return v.u.boolean;
        case ValueTag::kNumber:
            return v.u.number != 0.0 && !std::isnan(v.u.number);
        case ValueTag::kString:
            return !v.u.string->utf8.empty();
        case ValueTag::kObject:
            return true;
    }
    return false;
}

Value Vm::to_primitive(Value v, bool prefer_string, Completion& out) {
    if (!v.is_object()) return v;
    Object* obj = v.as_object();
    if (obj->class_name == "Symbol") {
        if (auto* bx = std::get_if<BoxedData>(&obj->data)) return bx->primitive;
    }
    Value exotic = get_prop(v, kSymToPrimitive, out);
    if (out.kind == CompletionKind::kThrow) return {};
    if (!exotic.is_nullish()) {
        if (!exotic.is_object() || !exotic.as_object()->callable()) {
            out = throw_error("TypeError", "Symbol.toPrimitive must be a function");
            return {};
        }
        Value r = call(exotic, v, {str(prefer_string ? "string" : "number")}, out);
        if (out.kind == CompletionKind::kThrow) return {};
        if (r.is_object()) {
            out = throw_error("TypeError", "Symbol.toPrimitive must return a primitive");
            return {};
        }
        return r;
    }
    const char* first = prefer_string ? "toString" : "valueOf";
    const char* second = prefer_string ? "valueOf" : "toString";
    for (const char* name : {first, second}) {
        Value m = get_prop(v, name, out);
        if (out.kind == CompletionKind::kThrow) return {};
        if (m.is_object() && m.as_object()->callable()) {
            Value r = call(m, v, {}, out);
            if (out.kind == CompletionKind::kThrow) return {};
            if (!r.is_object()) return r;
        }
    }
    if (auto* bx = std::get_if<BoxedData>(&obj->data)) return bx->primitive;
    out = throw_error("TypeError", "Cannot convert object to primitive value");
    return {};
}

double Vm::to_number(Value v, Completion& out) {
    switch (v.tag) {
        case ValueTag::kUndefined:
            return std::numeric_limits<double>::quiet_NaN();
        case ValueTag::kNull:
            return 0.0;
        case ValueTag::kBool:
            return v.u.boolean ? 1.0 : 0.0;
        case ValueTag::kNumber:
            return v.u.number;
        case ValueTag::kString:
            return parse_js_number_string(v.u.string->utf8);
        case ValueTag::kObject: {
            Value p = to_primitive(v, false, out);
            if (out.kind == CompletionKind::kThrow) return 0.0;
            return to_number(p, out);
        }
    }
    return 0.0;
}

std::string Vm::to_utf8(Value v, Completion& out) {
    std::string result;
    switch (v.tag) {
        case ValueTag::kUndefined: result = "undefined"; break;
        case ValueTag::kNull: result = "null"; break;
        case ValueTag::kBool: result = v.u.boolean ? "true" : "false"; break;
        case ValueTag::kNumber: result = number_to_string(v.u.number); break;
        case ValueTag::kString: result = v.u.string->utf8; break;
        case ValueTag::kObject: {
            Value p = to_primitive(v, true, out);
            if (out.kind == CompletionKind::kThrow) return {};
            return to_utf8(p, out);
        }
    }
    if (result.size() > limits_.max_string_bytes) {
        out = throw_error("RangeError", "string exceeds maximum allowed size");
        return {};
    }
    return result;
}

Value Vm::to_js_string(Value v, Completion& out) {
    if (v.is_string()) return v;
    return str_owned(to_utf8(v, out));
}

Object* Vm::to_object(Value v, Completion& out) {
    if (v.is_object()) return v.as_object();
    if (v.is_nullish()) {
        out = throw_error("TypeError", "Cannot convert undefined or null to object");
        return nullptr;
    }
    Object* proto = v.is_string() ? builtins.string_proto
                                  : (v.is_number() ? builtins.number_proto : builtins.boolean_proto);
    Object* o = new_object(proto, ObjKind::kBoxedPrimitive);
    o->class_name = v.is_string() ? "String" : (v.is_number() ? "Number" : "Boolean");
    o->data = BoxedData{v};
    if (v.is_string()) {
        define_own(o, "length", Property{Value(static_cast<double>(v.u.string->u16_length())),
                                         nullptr, nullptr, 0, false});
    }
    return o;
}

double Vm::to_integer_or_infinity(Value v, Completion& out) {
    const double n = to_number(v, out);
    if (out.kind == CompletionKind::kThrow) return 0.0;
    if (std::isnan(n)) return 0.0;
    if (std::isinf(n) || n == 0.0) return n;
    return std::trunc(n);
}

uint32_t Vm::to_uint32(Value v, Completion& out) {
    const double d = to_integer_or_infinity(v, out);
    if (!std::isfinite(d) || d == 0.0) return 0;
    double m = std::fmod(d, 4294967296.0);
    if (m < 0) m += 4294967296.0;
    return static_cast<uint32_t>(m);
}

int32_t Vm::to_int32(Value v, Completion& out) {
    return static_cast<int32_t>(to_uint32(v, out));
}

bool Vm::loose_equals(Value a, Value b, Completion& out) {
    if (a.tag == b.tag) return a.strict_equals(b);
    if (a.is_nullish() && b.is_nullish()) return true;
    if (a.is_number() && b.is_string()) return a.u.number == to_number(b, out);
    if (a.is_string() && b.is_number()) return to_number(a, out) == b.u.number;
    if (a.is_bool()) return loose_equals(Value(a.u.boolean ? 1.0 : 0.0), b, out);
    if (b.is_bool()) return loose_equals(a, Value(b.u.boolean ? 1.0 : 0.0), out);
    if ((a.is_string() || a.is_number()) && b.is_object()) {
        Value p = to_primitive(b, false, out);
        if (out.kind == CompletionKind::kThrow) return false;
        return loose_equals(a, p, out);
    }
    if (a.is_object() && (b.is_string() || b.is_number())) {
        Value p = to_primitive(a, false, out);
        if (out.kind == CompletionKind::kThrow) return false;
        return loose_equals(p, b, out);
    }
    return false;
}

// ---- Properties ----

void Vm::define_own(Object* obj, std::string key, Property prop) {
    uint32_t idx = 0;
    if (obj->kind == ObjKind::kArray && parse_array_index(key, idx) && !prop.accessor &&
        prop.writable()) {
        auto* ad = obj->as_array();
        if (idx >= limits_.max_array_length) return;
        if (idx >= ad->elems.size()) {
            ad->elems.resize(idx + 1);
            ad->present.resize(idx + 1, false);
        }
        ad->elems[idx] = prop.value;
        ad->present[idx] = true;
        return;
    }
    obj->props.set(std::move(key), prop);
}

void Vm::define_method(Object* obj, std::string_view name, NativeFn fn, int length,
                       Object* closure) {
    Object* f = new_native(std::string(name), fn, length, closure);
    define_own(obj, std::string(name), Property{Value(f), nullptr, nullptr, kBuiltinAttrs, false});
}

Value Vm::get_own_or_proto(Object* obj, std::string_view key, Value receiver, Completion& out) {
    Object* cur = obj;
    int guard = 0;
    uint32_t idx = 0;
    const bool is_idx = parse_array_index(key, idx);
    while (cur && guard++ < 2048) {
        if (const Property* p = cur->props.find(key)) {
            if (p->accessor) {
                if (!p->getter) return {};
                return call(Value(p->getter), receiver, {}, out);
            }
            return p->value;
        }
        if (cur->kind == ObjKind::kArray && key == "length")
            return Value(static_cast<double>(cur->as_array()->elems.size()));
        if (auto* ad = cur->as_array(); ad && is_idx) {
            if (idx < ad->elems.size() && ad->present[idx]) return ad->elems[idx];
        }
        if (auto* bx = std::get_if<BoxedData>(&cur->data);
            bx && bx->primitive.is_string() && key != "length") {
            if (is_idx) {
                const std::u16string u = utf8_to_u16(bx->primitive.u.string->utf8);
                if (idx < u.size()) return str_owned(u16_to_utf8(std::u16string_view(u).substr(idx, 1)));
            }
        }
        cur = cur->prototype;
    }
    if (obj->host_kind && host_get_hook) {
        Value hv;
        if (host_get_hook(*this, obj, key, &hv)) {
            if (has_exception()) {
                out = Completion::thrown(take_exception());
                return {};
            }
            return hv;
        }
    }
    return {};
}

Value Vm::get_prop(Value base, std::string_view key, Completion& out) {
    if (base.is_nullish()) {
        out = throw_error("TypeError", "Cannot read properties of " +
                                           std::string(base.is_null() ? "null" : "undefined") +
                                           " (reading '" + std::string(key) + "')");
        return {};
    }
    if (base.is_string()) {
        if (key == "length") return Value(static_cast<double>(base.u.string->u16_length()));
        uint32_t idx = 0;
        if (parse_array_index(key, idx)) {
            const std::u16string u = utf8_to_u16(base.u.string->utf8);
            if (idx < u.size()) return str_owned(u16_to_utf8(std::u16string_view(u).substr(idx, 1)));
            return {};
        }
        return get_own_or_proto(builtins.string_proto, key, base, out);
    }
    if (base.is_number()) return get_own_or_proto(builtins.number_proto, key, base, out);
    if (base.is_bool()) return get_own_or_proto(builtins.boolean_proto, key, base, out);
    return get_own_or_proto(base.as_object(), key, base, out);
}

Value Vm::get_prop_v(Value base, Value key, Completion& out) {
    Value prim = to_primitive(key, true, out);
    if (out.kind == CompletionKind::kThrow) return {};
    const std::string k = to_utf8(prim, out);
    if (out.kind == CompletionKind::kThrow) return {};
    return get_prop(base, k, out);
}

bool Vm::set_prop(Value base, std::string key, Value val, bool strict, Completion& out) {
    if (base.is_nullish()) {
        out = throw_error("TypeError", "Cannot set properties of " +
                                           std::string(base.is_null() ? "null" : "undefined") +
                                           " (setting '" + key + "')");
        return false;
    }
    if (!base.is_object()) {
        if (strict) out = throw_error("TypeError", "Cannot create property on primitive value");
        return !strict;
    }
    Object* obj = base.as_object();

    // Walk prototype chain for setters / read-only data properties.
    Object* cur = obj;
    int guard = 0;
    Property* own_direct = obj->props.find(key);
    if (!own_direct) {
        while (cur && guard++ < 2048) {
            if (const Property* p = cur->props.find(key)) {
                if (p->accessor) {
                    if (!p->setter) {
                        if (strict) out = throw_error("TypeError", "Cannot set property '" + key + "' which has only a getter");
                        return false;
                    }
                    call(Value(p->setter), base, {val}, out);
                    return out.kind != CompletionKind::kThrow;
                }
                if (!p->writable()) {
                    if (strict) out = throw_error("TypeError", "Cannot assign to read only property '" + key + "'");
                    return false;
                }
                break;
            }
            cur = cur->prototype;
        }
    }

    if (obj->kind == ObjKind::kArray && !own_direct) {
        auto* ad = obj->as_array();
        if (key == "length") {
            const double n = to_number(val, out);
            if (out.kind == CompletionKind::kThrow) return false;
            const uint32_t u = to_uint32(val, out);
            if (n != static_cast<double>(u) || n < 0) {
                out = throw_error("RangeError", "Invalid array length");
                return false;
            }
            if (u > limits_.max_array_length) {
                out = throw_error("RangeError", "Array length exceeds engine limit");
                return false;
            }
            ad->elems.resize(u);
            ad->present.resize(u, false);
            return true;
        }
        uint32_t idx = 0;
        if (parse_array_index(key, idx)) {
            if (idx >= limits_.max_array_length) {
                out = throw_error("RangeError", "Array index exceeds engine limit");
                return false;
            }
            if (!obj->extensible && idx >= ad->elems.size()) return false;
            if (idx >= ad->elems.size()) {
                allocated_bytes_ += (idx + 1 - ad->elems.size()) * 9;
                ad->elems.resize(idx + 1);
                ad->present.resize(idx + 1, false);
            }
            ad->elems[idx] = val;
            ad->present[idx] = true;
            if (obj == global_object_) {
                global_env_->vars[key] = EnvObj::Binding{val, false, true, true};
            }
            return true;
        }
    }

    if (!own_direct && obj->host_kind && host_set_hook) {
        if (host_set_hook(*this, obj, key, val)) {
            if (has_exception()) {
                out = Completion::thrown(take_exception());
                return false;
            }
            return true;
        }
    }
    if (own_direct) {
        if (own_direct->accessor) {
            if (!own_direct->setter) {
                if (strict) out = throw_error("TypeError", "Cannot set property '" + key + "' which has only a getter");
                return false;
            }
            call(Value(own_direct->setter), base, {val}, out);
            return out.kind != CompletionKind::kThrow;
        }
        if (!own_direct->writable()) {
            if (strict) out = throw_error("TypeError", "Cannot assign to read only property '" + key + "'");
            return false;
        }
        own_direct->value = val;
    } else {
        if (!obj->extensible) {
            if (strict) out = throw_error("TypeError", "Cannot add property '" + key + "', object is not extensible");
            return false;
        }
        obj->props.set(key, Property{val, nullptr, nullptr, kDefaultAttrs, false});
    }
    if (obj == global_object_) {
        auto it = global_env_->vars.find(key);
        if (it != global_env_->vars.end()) it->second.value = val;
        else global_env_->vars[key] = EnvObj::Binding{val, false, true, true};
    }
    return true;
}

bool Vm::set_prop_v(Value base, Value key, Value val, bool strict, Completion& out) {
    Value prim = to_primitive(key, true, out);
    if (out.kind == CompletionKind::kThrow) return false;
    return set_prop(base, to_utf8(prim, out), val, strict, out);
}

bool Vm::delete_prop(Value base, std::string_view key, Completion& out) {
    if (!base.is_object()) return true;
    Object* obj = base.as_object();
    if (const Property* p = obj->props.find(key)) {
        if (!p->configurable()) {
            out = throw_error("TypeError", "Cannot delete non-configurable property '" + std::string(key) + "'");
            return false;
        }
        obj->props.erase(key);
        if (obj == global_object_) global_env_->vars.erase(std::string(key));
        return true;
    }
    uint32_t idx = 0;
    if (auto* ad = obj->as_array(); ad && parse_array_index(key, idx) && idx < ad->present.size()) {
        ad->present[idx] = false;
        ad->elems[idx] = {};
    }
    return true;
}

bool Vm::has_prop(Value base, std::string_view key, Completion& out) {
    if (!base.is_object()) {
        out = throw_error("TypeError", "Right-hand side of 'in' should be an object");
        return false;
    }
    Object* cur = base.as_object();
    int guard = 0;
    uint32_t idx = 0;
    const bool is_idx = parse_array_index(key, idx);
    while (cur && guard++ < 2048) {
        if (cur->props.find(key)) return true;
        if (auto* ad = cur->as_array(); ad && (key == "length" || (is_idx && idx < ad->present.size() && ad->present[idx])))
            return true;
        if (auto* bx = std::get_if<BoxedData>(&cur->data); bx && bx->primitive.is_string() && is_idx) {
            if (idx < bx->primitive.u.string->u16_length()) return true;
        }
        cur = cur->prototype;
    }
    return false;
}

// ---- Calls & errors ----

Value Vm::call(Value fn, Value this_val, const std::vector<Value>& args, Completion& out) {
    return call_internal(fn, this_val, args, {}, false, out);
}

Value Vm::call_from_host(Value fn, Value this_val, const std::vector<Value>& args, Completion& out) {
    DepthGuard dg(*this);
    return call_internal(fn, this_val, args, {}, false, out);
}

Value Vm::call_internal(Value fn, Value this_val, const std::vector<Value>& args, Value new_target,
                        bool is_construct, Completion& out) {
    if (!consume_step()) {
        out = Completion::thrown(take_exception());
        return {};
    }
    if (!fn.is_object() || !fn.as_object()->callable()) {
        out = throw_error("TypeError", "value is not a function");
        return {};
    }
    if (depth_ >= static_cast<int>(limits_.max_call_depth)) {
        out = throw_error("RangeError", "Maximum call stack size exceeded");
        return {};
    }
    Object* f = fn.as_object();
    if (auto* bd = f->as_bound()) {
        std::vector<Value> all = bd->bound_args;
        all.insert(all.end(), args.begin(), args.end());
        if (is_construct) {
            Value nt = new_target.as_object() == f ? bd->target : new_target;
            return call_internal(bd->target, {}, all, nt, true, out);
        }
        return call_internal(bd->target, bd->bound_this, all, {}, false, out);
    }
    if (is_construct && f->kind == ObjKind::kNativeFunction) {
        // Only constructable natives allowed through `construct`; others fall through to check.
    }
    if (auto* nd = f->as_native()) {
        if (is_construct && !nd->constructable) {
            out = throw_error("TypeError", f->class_name + " is not a constructor");
            return {};
        }
        DepthGuard dg(*this);
        CallContext ctx{this_val, args, f, nd->closure_obj, new_target, *this};
        Value r = nd->fn(ctx);
        if (pending_exception_) {
            out = Completion::thrown(take_exception());
            return {};
        }
        out = Completion::normal(r);
        return r;
    }
    if (f->kind == ObjKind::kFunction) {
        DepthGuard dg(*this);
        out = interpret_call(*this, f, this_val, args, new_target, is_construct);
        if (out.kind == CompletionKind::kThrow) take_exception();  // carried by Completion now
        return out.value;
    }
    out = throw_error("TypeError", "value is not callable");
    return {};
}

Value Vm::construct(Value fn, const std::vector<Value>& args, Value new_target, Completion& out) {
    if (new_target.is_undefined()) new_target = fn;
    return call_internal(fn, {}, args, new_target, true, out);
}

std::string Vm::capture_stack() const {
    std::string s;
    for (auto it = stack_.rbegin(); it != stack_.rend() && s.size() < 4096; ++it) {
        s += "\n    at " + (it->name.empty() ? std::string("<anonymous>") : it->name) + " (" +
             it->file + ":" + std::to_string(it->line) + ")";
    }
    return s;
}

Value Vm::make_error(std::string_view name, std::string_view message) {
    Object* proto = builtins.error_proto;
    bool custom_name = false;
    if (auto it = builtins.error_ctors.find(name);
        it != builtins.error_ctors.end() && it->second) {
        Completion c;
        Value p = get_prop(Value(it->second), "prototype", c);
        if (p.is_object()) proto = p.as_object();
    } else if (name != "Error") {
        custom_name = true;  // e.g. DOMException names: HierarchyRequestError, NotFoundError...
    }
    Object* e = new_object(proto, ObjKind::kError);
    if (custom_name) define_own(e, "name", Property{str(name), nullptr, nullptr, kBuiltinAttrs, false});
    e->class_name = std::string(name);
    e->data = ErrorData{std::string(name), capture_stack()};
    define_own(e, "message", Property{str(message), nullptr, nullptr, kBuiltinAttrs, false});
    const std::string header = std::string(name) + (message.empty() ? "" : ": " + std::string(message));
    define_own(e, "stack",
               Property{str_owned(header + std::get<ErrorData>(e->data).stack), nullptr, nullptr,
                        kBuiltinAttrs, false});
    return Value(e);
}

Completion Vm::throw_error(std::string_view name, std::string_view message) {
    if (pending_exception_) return Completion::thrown(*pending_exception_);
    Value e = make_error(name, message);
    pending_exception_ = e;
    return Completion::thrown(e);
}

std::string Vm::format_exception(Value exc) {
    if (exc.is_object() && exc.as_object()->as_error()) {
        Completion c;
        Value st = get_prop(exc, "stack", c);
        if (st.is_string()) return st.u.string->utf8;
    }
    Completion c;
    std::string s = to_utf8(exc, c);
    return c.kind == CompletionKind::kThrow ? "Uncaught exception" : s;
}

// ---- Script entry points ----

EvalResult Vm::execute(std::string_view source, std::string filename) {
    return execute_in_env(source, global_env_, std::move(filename));
}

EvalResult Vm::execute_in_env(std::string_view source, EnvObj* env, std::string filename) {
    DepthGuard dg(*this);
    reset_fuel();
    ParseResult pr = parse_script(source);
    if (!pr.ok()) {
        EvalResult r;
        r.error = filename + ":" + std::to_string(pr.error_line) + ": SyntaxError: " + pr.error;
        r.exception = make_error("SyntaxError", pr.error);
        return r;
    }
    Node* prog = pr.program;
    retain_arena(std::move(pr.arena));
    const std::string saved_file = current_file_;
    current_file_ = std::move(filename);
    Completion c = interpret_program(*this, prog, env);
    current_file_ = saved_file;
    EvalResult r;
    if (c.kind == CompletionKind::kThrow) {
        r.ok = false;
        r.exception = c.value;
        r.error = format_exception(c.value);
    } else {
        r.ok = true;
        r.value = c.value;
    }
    return r;
}

EvalResult Vm::eval_expression(std::string_view source, EnvObj* env) {
    return execute_in_env(source, env ? env : global_env_, "<eval>");
}

// ---- Promises & event loop ----

Object* Vm::new_promise() {
    Object* p = new_object(builtins.promise_proto, ObjKind::kPromise);
    p->class_name = "Promise";
    p->data = PromiseData{};
    return p;
}

Object* Vm::make_promise_capability(Object* promise, bool is_resolve) {
    Object* st = new_object(builtins.object_proto);
    define_own(st, "promise", Property{Value(promise), nullptr, nullptr, kDefaultAttrs, false});
    define_own(st, "done", Property{Value(false), nullptr, nullptr, kDefaultAttrs, false});
    Object* fn = new_native(is_resolve ? "PromiseResolve" : "PromiseReject",
                            native_promise_capability, 1, st);
    return fn;
}

Value Vm::promise_resolve_value(Value v) {
    if (v.is_object()) {
        if (auto* pd = v.as_object()->as_promise()) {
            (void)pd;
            return v;
        }
    }
    Object* p = new_promise();
    Object* res = make_promise_capability(p, true);
    Completion c;
    call(Value(res), {}, {v}, c);
    if (c.kind == CompletionKind::kThrow) take_exception();
    return Value(p);
}

void Vm::settle_promise(Object* promise, bool fulfilled, Value result) {
    auto* pd = promise ? promise->as_promise() : nullptr;
    if (!pd || pd->state != PromiseState::kPending) return;
    pd->state = fulfilled ? PromiseState::kFulfilled : PromiseState::kRejected;
    pd->result = result;
    enqueue_promise_reactions(promise);
    pd->reactions.clear();
}

void Vm::enqueue_promise_reactions(Object* promise) {
    auto* pd = promise->as_promise();
    if (!pd) return;
    for (const auto& r : pd->reactions) {
        Object* env = new_object(builtins.object_proto);
        const bool ok = pd->state == PromiseState::kFulfilled;
        define_own(env, "handler",
                   Property{ok ? r.on_fulfilled : r.on_rejected, nullptr, nullptr, kDefaultAttrs, false});
        define_own(env, "result", Property{pd->result, nullptr, nullptr, kDefaultAttrs, false});
        define_own(env, "fulfilled", Property{Value(ok), nullptr, nullptr, kDefaultAttrs, false});
        define_own(env, "resolve",
                   Property{r.next_resolve ? Value(r.next_resolve) : Value(), nullptr, nullptr,
                            kDefaultAttrs, false});
        define_own(env, "reject",
                   Property{r.next_reject ? Value(r.next_reject) : Value(), nullptr, nullptr,
                            kDefaultAttrs, false});
        enqueue_job(env, native_reaction_job, "PromiseReaction");
    }
}

void Vm::perform_then(Object* promise, Value on_ok, Value on_err, Object* cap_promise,
                      Object* cap_resolve, Object* cap_reject) {
    auto* pd = promise ? promise->as_promise() : nullptr;
    if (!pd) return;
    if (on_err.is_object() && on_err.as_object()->callable()) pd->handled = true;
    PromiseReaction r{on_ok, on_err, cap_promise, cap_resolve, cap_reject};
    if (pd->state == PromiseState::kPending) {
        pd->reactions.push_back(r);
    } else {
        // Temporarily append so enqueue_promise_reactions emits just this reaction.
        auto saved = std::move(pd->reactions);
        pd->reactions = {r};
        enqueue_promise_reactions(promise);
        pd->reactions = std::move(saved);
    }
}

Object* Vm::promise_then(Object* promise, Value on_ok, Value on_err) {
    Object* next = new_promise();
    Object* res = make_promise_capability(next, true);
    Object* rej = make_promise_capability(next, false);
    perform_then(promise, on_ok, on_err, next, res, rej);
    return next;
}

void Vm::enqueue_job(Object* closure, NativeFn fn, std::string label) {
    microtasks_.push_back(Job{closure, fn, std::move(label)});
}

size_t Vm::drain_microtasks(uint64_t max_jobs) {
    size_t ran = 0;
    while (!microtasks_.empty() && ran < max_jobs) {
        Job job = microtasks_.front();
        microtasks_.pop_front();
        DepthGuard dg(*this);
        CallContext ctx{{}, empty_args(), nullptr, job.closure, {}, *this};
        if (job.fn) job.fn(ctx);
        if (pending_exception_) {
            Value e = take_exception();
            unhandled_rejections.push_back(format_exception(e));
        }
        ++ran;
    }
    return ran;
}

uint32_t Vm::set_timer(Value callback, double delay_ms, std::vector<Value> args, bool interval) {
    const uint32_t id = next_timer_id_++;
    if (interval && delay_ms < 1.0) delay_ms = 1.0;
    TimerTask t;
    t.id = id;
    t.due_ms = now_ms_ + delay_ms;
    t.seq = next_timer_seq_++;
    t.callback = callback;
    t.args = std::move(args);
    t.repeat_ms = interval ? delay_ms : 0.0;
    timers_.push_back(std::move(t));
    return id;
}

void Vm::clear_timer(uint32_t id) {
    for (auto& t : timers_) {
        if (t.id == id) t.cancelled = true;
    }
}

size_t Vm::pending_timer_count() const {
    size_t n = 0;
    for (const auto& t : timers_) {
        if (!t.cancelled) ++n;
    }
    return n;
}

void Vm::enqueue_macrotask(Object* closure, NativeFn fn, double delay_ms, std::string label) {
    (void)label;
    Object* thunk = new_native("macrotask", fn, 0, closure);
    set_timer(Value(thunk), delay_ms, {}, false);
}

bool Vm::run_event_loop(double advance_ms, uint64_t max_turns) {
    const double target = now_ms_ + advance_ms;
    drain_microtasks();
    uint64_t turns = 0;
    while (turns < max_turns) {
        std::erase_if(timers_, [](const TimerTask& t) { return t.cancelled; });
        size_t best = timers_.size();
        for (size_t i = 0; i < timers_.size(); ++i) {
            if (timers_[i].due_ms > target) continue;
            if (best == timers_.size() || timers_[i].due_ms < timers_[best].due_ms ||
                (timers_[i].due_ms == timers_[best].due_ms && timers_[i].seq < timers_[best].seq)) {
                best = i;
            }
        }
        if (best == timers_.size()) break;
        TimerTask task = timers_[best];
        now_ms_ = std::max(now_ms_, task.due_ms);
        if (task.repeat_ms > 0.0) {
            timers_[best].due_ms = now_ms_ + task.repeat_ms;
        } else {
            timers_.erase(timers_.begin() + static_cast<std::ptrdiff_t>(best));
        }
        if (task.callback.is_object() && task.callback.as_object()->callable()) {
            Completion c;
            call_from_host(task.callback, {}, task.args, c);
            if (c.kind == CompletionKind::kThrow) {
                unhandled_rejections.push_back("Uncaught (in timer) " + format_exception(c.value));
            }
        }
        drain_microtasks();
        ++turns;
    }
    now_ms_ = target;
    check_unhandled_rejections();
    if (depth_ == 0 && allocated_bytes_ >= next_gc_bytes_) collect_garbage();
    return microtasks_.empty() && pending_timer_count() == 0;
}

void Vm::check_unhandled_rejections() {
    for (auto& op : objects_) {
        auto* pd = op->as_promise();
        if (pd && pd->state == PromiseState::kRejected && !pd->handled && !pd->reported_unhandled) {
            pd->reported_unhandled = true;
            unhandled_rejections.push_back("Unhandled Promise rejection: " + format_exception(pd->result));
        }
    }
}

// ---- Iteration helpers ----

std::vector<Value> Vm::iter_values(Value iterable, Completion& out) {
    std::vector<Value> vals;
    if (iterable.is_nullish()) {
        out = throw_error("TypeError", "value is not iterable");
        return vals;
    }
    if (iterable.is_string()) {
        // Iterate by Unicode code points per StringIterator.
        const std::u16string u = utf8_to_u16(iterable.u.string->utf8);
        for (size_t i = 0; i < u.size(); ++i) {
            size_t len = 1;
            if (u[i] >= 0xD800 && u[i] <= 0xDBFF && i + 1 < u.size() && u[i + 1] >= 0xDC00 &&
                u[i + 1] <= 0xDFFF) {
                len = 2;
            }
            vals.push_back(str_owned(u16_to_utf8(std::u16string_view(u).substr(i, len))));
            i += len - 1;
        }
        return vals;
    }
    Value method = get_prop(iterable, kSymIterator, out);
    if (out.kind == CompletionKind::kThrow) return vals;
    if (!method.is_nullish()) {
        if (!method.is_object() || !method.as_object()->callable()) {
            out = throw_error("TypeError", "Symbol.iterator is not a function");
            return vals;
        }
        Value iter = call(method, iterable, {}, out);
        if (out.kind == CompletionKind::kThrow) return vals;
        while (vals.size() < limits_.max_array_length && consume_step()) {
            Value step_fn = get_prop(iter, "next", out);
            if (out.kind == CompletionKind::kThrow) return vals;
            Value res = call(step_fn, iter, {}, out);
            if (out.kind == CompletionKind::kThrow) return vals;
            Value done = get_prop(res, "done", out);
            if (out.kind == CompletionKind::kThrow) return vals;
            if (to_boolean(done)) break;
            Value v = get_prop(res, "value", out);
            if (out.kind == CompletionKind::kThrow) return vals;
            vals.push_back(v);
        }
        if (pending_exception_) {
            out = Completion::thrown(take_exception());
            vals.clear();
        }
        return vals;
    }
    if (auto* ad = iterable.as_object()->as_array()) {
        for (size_t i = 0; i < ad->elems.size(); ++i) {
            vals.push_back(ad->present[i] ? ad->elems[i] : Value());
        }
        return vals;
    }
    out = throw_error("TypeError", "object is not iterable");
    return vals;
}

std::vector<Value> Vm::iter_keys(Value obj, Completion& out) {
    std::vector<Value> keys;
    Object* cur = to_object(obj, out);
    if (out.kind == CompletionKind::kThrow) return keys;
    std::unordered_map<std::string, bool> seen;
    int guard = 0;
    while (cur && guard++ < 2048) {
        if (auto* ad = cur->as_array()) {
            for (size_t i = 0; i < ad->present.size(); ++i) {
                if (!ad->present[i]) continue;
                std::string k = std::to_string(i);
                if (seen.emplace(k, true).second) keys.push_back(str(k));
            }
        }
        for (const auto& s : cur->props.slots()) {
            if (s.key.size() > 0 && s.key[0] == '\x01') continue;  // symbols excluded from for-in
            if (s.prop.enumerable() && seen.emplace(s.key, true).second) keys.push_back(str(s.key));
        }
        if (cur->host_kind && host_keys_hook) {
            for (const auto& k : host_keys_hook(*this, cur, true)) {
                if (!k.empty() && k[0] != '\x01' && seen.emplace(k, true).second) keys.push_back(str(k));
            }
        }
        cur = cur->prototype;
    }
    return keys;
}

void Vm::install_intrinsics() {
    builtins.object_proto = new_object(nullptr);
    builtins.object_proto->class_name = "Object.prototype";
    builtins.function_proto = new_native("Function.prototype", native_empty, 0);
    builtins.array_proto = new_object(builtins.object_proto, ObjKind::kArray);
    builtins.array_proto->data = ArrayData{};
    builtins.array_proto->class_name = "Array.prototype";
    builtins.string_proto = new_object(builtins.object_proto, ObjKind::kBoxedPrimitive);
    builtins.string_proto->class_name = "String";
    builtins.string_proto->data = BoxedData{str("")};
    builtins.number_proto = new_object(builtins.object_proto, ObjKind::kBoxedPrimitive);
    builtins.number_proto->class_name = "Number";
    builtins.number_proto->data = BoxedData{Value(0.0)};
    builtins.boolean_proto = new_object(builtins.object_proto, ObjKind::kBoxedPrimitive);
    builtins.boolean_proto->class_name = "Boolean";
    builtins.boolean_proto->data = BoxedData{Value(false)};
    builtins.error_proto = new_object(builtins.object_proto, ObjKind::kError);
    builtins.error_proto->data = ErrorData{"Error", ""};
    builtins.promise_proto = new_object(builtins.object_proto);
    builtins.promise_proto->class_name = "Promise.prototype";
    builtins.regexp_proto = new_object(builtins.object_proto);
    builtins.regexp_proto->class_name = "RegExp.prototype";
    builtins.iterator_proto = new_object(builtins.object_proto);
    builtins.iterator_proto->class_name = "Iterator";
    builtins.array_iterator_proto = new_object(builtins.iterator_proto);
    builtins.array_iterator_proto->class_name = "Array Iterator";
    define_method(builtins.array_iterator_proto, "next", native_array_iterator_next, 0);
    Object* self_iter = new_native("[Symbol.iterator]", [](CallContext& c) { return c.this_val; }, 0);
    define_own(builtins.iterator_proto, std::string(kSymIterator),
               Property{Value(self_iter), nullptr, nullptr, kBuiltinAttrs, false});
    define_own(builtins.array_iterator_proto, std::string(kSymIterator),
               Property{Value(self_iter), nullptr, nullptr, kBuiltinAttrs, false});
}

void Vm::install_toy_helpers() {
    Object* await_fn = new_native("__toyAwait", native_toy_await, 2);
    define_own(global_object_, "__toyAwait",
               Property{Value(await_fn), nullptr, nullptr, kBuiltinAttrs, false});
    define_own(global_object_, "__toyIterValues",
               Property{Value(new_native("__toyIterValues", native_iter_values, 1)), nullptr,
                        nullptr, kBuiltinAttrs, false});
    define_own(global_object_, "__toyIterKeys",
               Property{Value(new_native("__toyIterKeys", native_iter_keys, 1)), nullptr, nullptr,
                        kBuiltinAttrs, false});

    Object* sto = new_native("setTimeout", native_set_timeout, 2);
    sto->class_name = "setTimeout";
    Object* sti = new_native("setInterval", native_set_timeout, 2);
    sti->class_name = "setInterval";
    set_global("setTimeout", Value(sto));
    set_global("setInterval", Value(sti));
    set_global("clearTimeout", Value(new_native("clearTimeout", native_clear_timeout, 1)));
    set_global("clearInterval", Value(new_native("clearInterval", native_clear_timeout, 1)));
    set_global("queueMicrotask", Value(new_native("queueMicrotask", native_queue_microtask, 1)));
}

Object* Vm::make_array_iterator(std::vector<Value> items, int kind) {
    Object* it = new_object(builtins.array_iterator_proto, ObjKind::kIterator);
    it->data = IteratorData{{}, std::move(items), 0, kind};
    return it;
}

const std::vector<Value>& Vm::empty_args() {
    static const std::vector<Value> kEmpty;
    return kEmpty;
}

}  // namespace toy::js

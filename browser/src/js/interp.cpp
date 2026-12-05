#include <algorithm>
#include <cmath>
#include <limits>

#include "toy/js/vm.hpp"

namespace toy::js {

namespace {

constexpr std::string_view kSymHasInstance = "\x01Symbol.hasInstance";

struct Reference {
    enum class Kind : uint8_t { kInvalid, kEnv, kProperty, kUnresolvable } kind = Kind::kInvalid;
    EnvObj* env = nullptr;
    std::string name;
    Value base;
    std::string key;
};

class Interpreter {
public:
    explicit Interpreter(Vm& vm) : vm_(vm) {}

    Completion run_program(const Node* prog, EnvObj* env) {
        hoist_declarations(prog, env, true);
        return run_statements(prog->list, env);
    }

    Completion call_user(Object* fn, Value this_val, const std::vector<Value>& args,
                         Value new_target, bool is_construct) {
        auto* fd = fn->as_function();
        const Node* node = fd->node;
        EnvObj* closure = fd->env;
        std::string fn_name = fn->class_name;
        if (!node->text.empty()) fn_name = node->text;
        vm_.push_frame(fn_name.empty() ? "<anonymous>" : fn_name, node->line);
        struct Pop {
            Vm& vm;
            ~Pop() { vm.pop_frame(); }
        } pop{vm_};

        // Named function expression self-binding.
        if (!node->flag2 && !node->text.empty()) {
            EnvObj* name_env = vm_.new_env(closure, false);
            name_env->vars[node->text] = EnvObj::Binding{Value(fn), true, true, false};
            closure = name_env;
        }

        Completion c;
        Value actual_this = this_val;
        Object* constructed = nullptr;
        if (is_construct) {
            Object* proto = vm_.builtins.object_proto;
            Value nt = new_target.is_undefined() ? Value(fn) : new_target;
            Value pv = vm_.get_prop(nt, "prototype", c);
            if (c.kind == CompletionKind::kThrow) return c;
            if (pv.is_object()) proto = pv.as_object();
            constructed = vm_.new_object(proto);
            actual_this = Value(constructed);
        } else if (fd->is_arrow) {
            if (fd->has_lexical_this) actual_this = fd->lexical_this;
            else actual_this = find_lexical_this(fd->env);
        } else if (this_val.is_nullish()) {
            actual_this = Value(vm_.global_object());
        } else if (!this_val.is_object()) {
            Object* boxed = vm_.to_object(this_val, c);
            if (c.kind == CompletionKind::kThrow) return c;
            actual_this = Value(boxed);
        }

        EnvObj* fenv = vm_.new_env(closure, true);
        fenv->this_value = actual_this;
        fenv->has_this = true;

        // `arguments` object for non-arrow functions.
        if (!fd->is_arrow) {
            Object* arg_obj = vm_.new_object(vm_.builtins.object_proto);
            arg_obj->class_name = "Arguments";
            for (size_t i = 0; i < args.size(); ++i) {
                vm_.define_own(arg_obj, std::to_string(i),
                               Property{args[i], nullptr, nullptr, kDefaultAttrs, false});
            }
            vm_.define_own(arg_obj, "length",
                           Property{Value(static_cast<double>(args.size())), nullptr, nullptr,
                                    kBuiltinAttrs, false});
            vm_.define_own(arg_obj, "callee",
                           Property{Value(fn), nullptr, nullptr, kBuiltinAttrs, false});
            fenv->vars["arguments"] = EnvObj::Binding{Value(arg_obj), false, true, false};
        }

        // Parameter bindings (with defaults & destructuring).
        for (size_t i = 0; i < node->list.size(); ++i) {
            const Node* param = node->list[i];
            if (param->kind == NodeKind::kRest) {
                std::vector<Value> rest;
                if (i < args.size()) rest.assign(args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
                c = bind_pattern(param->a, Value(vm_.new_array(std::move(rest))), fenv, BindMode::kVar);
            } else {
                Value v = i < args.size() ? args[i] : Value();
                c = bind_pattern(param, v, fenv, BindMode::kLet);
            }
            if (c.kind == CompletionKind::kThrow) return settle_async(fn, fd, nullptr, c);
        }

        Object* async_promise = nullptr;
        if (fd->is_async) {
            async_promise = vm_.new_promise();
            fenv->vars["__resolve__"] =
                EnvObj::Binding{Value(vm_.make_promise_capability(async_promise, true)), true, true, false};
            fenv->vars["__reject__"] =
                EnvObj::Binding{Value(vm_.make_promise_capability(async_promise, false)), true, true, false};
        }

        hoist_declarations(node->a, fenv, true);
        // Function body block shares fenv so top-level `let`/`const` live in function scope.
        declare_lexicals(node->a, fenv);
        c = run_statements(node->a->list, fenv);

        if (fd->is_async) {
            return settle_async(fn, fd, async_promise, c);
        }
        if (c.kind == CompletionKind::kThrow) return c;
        if (is_construct) {
            if (c.kind == CompletionKind::kReturn && c.value.is_object()) {
                return Completion::normal(c.value);
            }
            return Completion::normal(Value(constructed));
        }
        return Completion::normal(c.kind == CompletionKind::kReturn ? c.value : Value());
    }

private:
    enum class BindMode : uint8_t { kAssign, kVar, kLet, kConst };

    Vm& vm_;

    Value find_lexical_this(EnvObj* env) const {
        for (EnvObj* e = env; e; e = e->parent) {
            if (e->has_this) return e->this_value;
        }
        return Value(vm_.global_object());
    }

    Completion settle_async(Object*, FunctionData*, Object* promise, const Completion& body_c) {
        if (!promise) {
            if (body_c.kind == CompletionKind::kThrow) {
                Object* p = vm_.new_promise();
                vm_.settle_promise(p, false, body_c.value);
                return Completion::normal(Value(p));
            }
            return body_c;
        }
        auto* pd = promise->as_promise();
        if (body_c.kind == CompletionKind::kThrow) {
            vm_.settle_promise(promise, false, body_c.value);
        } else if (body_c.kind == CompletionKind::kReturn &&
                   body_c.value.is_object() &&
                   body_c.value.as_object() == vm_.suspended_sentinel()) {
            // Suspended at __toyAwait; continuation will settle the promise.
        } else if (pd && pd->state == PromiseState::kPending) {
            Object* res = vm_.make_promise_capability(promise, true);
            Completion c2;
            vm_.call(Value(res), {},
                     {body_c.kind == CompletionKind::kReturn ? body_c.value : Value()}, c2);
        }
        return Completion::normal(Value(promise));
    }

    static bool is_function_decl(const Node* n) { return n && n->kind == NodeKind::kFunctionDecl; }

    // Collects `var` names & function declarations up to nearest function boundary.
    void collect_hoisted(const Node* n, std::vector<std::string>& vars,
                         std::vector<const Node*>& funcs, bool top_level) {
        if (!n) return;
        if (n->kind == NodeKind::kFunction) return;
        if (n->kind == NodeKind::kFunctionDecl) {
            funcs.push_back(n);
            if (!top_level) return;  // Annex B block-level functions also hoisted as var
            return;
        }
        if (n->kind == NodeKind::kVarDecl && n->text == "var") {
            for (const Node* p : n->list) collect_pattern_vars(p, vars);
            for (const Node* init : n->list2) collect_hoisted(init, vars, funcs, false);
            return;
        }
        if (n->kind == NodeKind::kForInOf) {
            if (n->a && n->a->kind == NodeKind::kVarDecl) collect_hoisted(n->a, vars, funcs, false);
            collect_hoisted(n->b, vars, funcs, false);
            collect_hoisted(n->c, vars, funcs, false);
            return;
        }
        collect_hoisted(n->a, vars, funcs, false);
        collect_hoisted(n->b, vars, funcs, false);
        collect_hoisted(n->c, vars, funcs, false);
        collect_hoisted(n->d, vars, funcs, false);
        for (const Node* c : n->list) collect_hoisted(c, vars, funcs, false);
        for (const Node* c : n->list2) collect_hoisted(c, vars, funcs, false);
        for (const auto& p : n->props) {
            collect_hoisted(p.key_expr, vars, funcs, false);
            collect_hoisted(p.value, vars, funcs, false);
        }
    }

    static void collect_pattern_vars(const Node* pat, std::vector<std::string>& out) {
        if (!pat) return;
        switch (pat->kind) {
            case NodeKind::kIdentifier:
                out.push_back(pat->text);
                break;
            case NodeKind::kAssignPattern:
            case NodeKind::kRest:
                collect_pattern_vars(pat->a, out);
                break;
            case NodeKind::kArrayPattern:
                for (const Node* c : pat->list) collect_pattern_vars(c, out);
                break;
            case NodeKind::kObjectPattern:
                for (const auto& p : pat->props) collect_pattern_vars(p.value, out);
                break;
            default:
                break;
        }
    }

    void hoist_declarations(const Node* block_or_prog, EnvObj* fenv, bool) {
        if (!block_or_prog) return;
        std::vector<std::string> vars;
        std::vector<const Node*> funcs;
        for (const Node* s : block_or_prog->list) {
            if (is_function_decl(s)) {
                funcs.push_back(s);
                vars.push_back(s->a->text);
            } else {
                collect_hoisted(s, vars, funcs, false);
            }
        }
        const bool is_global = fenv == vm_.global_env();
        for (const auto& name : vars) {
            if (name.empty()) continue;
            if (is_global) {
                if (!vm_.global_object()->props.find(name)) {
                    vm_.define_own(vm_.global_object(), name,
                                   Property{{}, nullptr, nullptr, kWritable | kEnumerable, false});
                }
                if (!fenv->vars.count(name)) {
                    fenv->vars[name] = EnvObj::Binding{{}, false, true, false};
                }
            } else if (!fenv->vars.count(name)) {
                fenv->vars[name] = EnvObj::Binding{{}, false, true, false};
            }
        }
        for (const Node* fd : funcs) {
            Object* fn = vm_.make_function(fd->a, fenv);
            Completion c = assign_var_hoisted(fd->a->text, Value(fn), fenv);
            (void)c;
        }
    }

    Completion assign_var_hoisted(const std::string& name, Value v, EnvObj* fenv) {
        Completion c;
        if (fenv == vm_.global_env()) {
            vm_.set_prop(Value(vm_.global_object()), name, v, false, c);
            fenv->vars[name] = EnvObj::Binding{v, false, true, false};
        } else {
            fenv->vars[name] = EnvObj::Binding{v, false, true, false};
        }
        return c;
    }

    void declare_lexicals(const Node* block, EnvObj* env) {
        if (!block) return;
        for (const Node* s : block->list) {
            if (!s) continue;
            if (s->kind == NodeKind::kVarDecl && s->text != "var") {
                std::vector<std::string> names;
                for (const Node* p : s->list) collect_pattern_vars(p, names);
                for (const auto& name : names) {
                    env->vars[name] =
                        EnvObj::Binding{{}, s->text == "const", false, false};
                }
            } else if (s->kind == NodeKind::kFunctionDecl && env != vm_.global_env() &&
                       env->function_scope == false) {
                env->vars[s->a->text] = EnvObj::Binding{{}, false, false, false};
            }
        }
    }

    // ---- Identifier / Reference resolution ----

    Reference resolve_identifier(const std::string& name, EnvObj* env) {
        for (EnvObj* e = env; e; e = e->parent) {
            if (e->with_object) {
                Completion hc;
                if (vm_.has_prop(Value(e->with_object), name, hc)) {
                    return Reference{Reference::Kind::kProperty, nullptr, name,
                                     Value(e->with_object), name};
                }
                if (hc.kind == CompletionKind::kThrow) vm_.take_exception();
            }
            if (auto it = e->vars.find(name); it != e->vars.end()) {
                return Reference{Reference::Kind::kEnv, e, name, {}, {}};
            }
        }
        if (vm_.global_object()->props.find(name)) {
            return Reference{Reference::Kind::kProperty, nullptr, name, Value(vm_.global_object()), name};
        }
        return Reference{Reference::Kind::kUnresolvable, env, name, {}, {}};
    }

    Value read_ref(const Reference& r, Completion& out) {
        switch (r.kind) {
            case Reference::Kind::kEnv: {
                auto it = r.env->vars.find(r.name);
                if (it == r.env->vars.end()) break;
                if (!it->second.initialized) {
                    out = vm_.throw_error("ReferenceError",
                                          "Cannot access '" + r.name + "' before initialization");
                    return {};
                }
                return it->second.value;
            }
            case Reference::Kind::kProperty:
                return vm_.get_prop(r.base, r.key, out);
            case Reference::Kind::kUnresolvable:
                out = vm_.throw_error("ReferenceError", r.name + " is not defined");
                return {};
            case Reference::Kind::kInvalid:
                out = vm_.throw_error("ReferenceError", "Invalid left-hand side");
                return {};
        }
        out = vm_.throw_error("ReferenceError", r.name + " is not defined");
        return {};
    }

    bool write_ref(const Reference& r, Value v, Completion& out) {
        switch (r.kind) {
            case Reference::Kind::kEnv: {
                auto it = r.env->vars.find(r.name);
                if (it == r.env->vars.end()) break;
                if (!it->second.initialized) {
                    out = vm_.throw_error("ReferenceError",
                                          "Cannot access '" + r.name + "' before initialization");
                    return false;
                }
                if (it->second.is_const) {
                    out = vm_.throw_error("TypeError", "Assignment to constant variable '" + r.name + "'");
                    return false;
                }
                it->second.value = v;
                if (r.env == vm_.global_env() && vm_.global_object()->props.find(r.name)) {
                    Completion pc;
                    vm_.set_prop(Value(vm_.global_object()), r.name, v, false, pc);
                }
                return true;
            }
            case Reference::Kind::kProperty:
                if (vm_.set_prop(r.base, r.key, v, true, out)) return true;
                if (out.kind == CompletionKind::kNormal && vm_.has_exception())
                    out = Completion::thrown(vm_.take_exception());
                return false;
            case Reference::Kind::kUnresolvable:
                // Sloppy-mode implicit global.
                vm_.set_global(r.name, v, true);
                return true;
            case Reference::Kind::kInvalid:
                out = vm_.throw_error("ReferenceError", "Invalid left-hand side in assignment");
                return false;
        }
        vm_.set_global(r.name, v, true);
        return true;
    }

    // ---- Pattern binding ----

    Completion bind_pattern(const Node* pat, Value v, EnvObj* env, BindMode mode) {
        Completion c;
        if (!pat) return c;
        switch (pat->kind) {
            case NodeKind::kIdentifier: {
                if (mode == BindMode::kAssign) {
                    Reference r = resolve_identifier(pat->text, env);
                    write_ref(r, v, c);
                    return c;
                }
                if (mode == BindMode::kVar) {
                    if (env == vm_.global_env()) return assign_var_hoisted(pat->text, v, env);
                    auto it = env->vars.find(pat->text);
                    if (it != env->vars.end()) it->second = EnvObj::Binding{v, false, true, false};
                    else env->vars[pat->text] = EnvObj::Binding{v, false, true, false};
                    return c;
                }
                const bool is_const = mode == BindMode::kConst;
                auto it = env->vars.find(pat->text);
                if (it != env->vars.end() && !it->second.initialized) {
                    it->second.value = v;
                    it->second.initialized = true;
                    it->second.is_const = is_const;
                } else {
                    env->vars[pat->text] = EnvObj::Binding{v, is_const, true, false};
                }
                return c;
            }
            case NodeKind::kMember: {
                Reference r = eval_member_ref(pat, env, c);
                if (c.kind == CompletionKind::kThrow) return c;
                write_ref(r, v, c);
                return c;
            }
            case NodeKind::kAssignPattern: {
                Value use = v;
                if (v.is_undefined()) {
                    Completion dc = eval(pat->b, env);
                    if (dc.kind == CompletionKind::kThrow) return dc;
                    use = dc.value;
                }
                return bind_pattern(pat->a, use, env, mode);
            }
            case NodeKind::kRest:
                return bind_pattern(pat->a, v, env, mode);
            case NodeKind::kArrayPattern: {
                std::vector<Value> items = vm_.iter_values(v, c);
                if (c.kind == CompletionKind::kThrow) return c;
                size_t idx = 0;
                for (const Node* el : pat->list) {
                    if (!el) {
                        ++idx;
                        continue;
                    }
                    if (el->kind == NodeKind::kRest) {
                        std::vector<Value> rest;
                        if (idx < items.size()) {
                            rest.assign(items.begin() + static_cast<std::ptrdiff_t>(idx), items.end());
                        }
                        return bind_pattern(el->a, Value(vm_.new_array(std::move(rest))), env, mode);
                    }
                    Value item = idx < items.size() ? items[idx] : Value();
                    ++idx;
                    c = bind_pattern(el, item, env, mode);
                    if (c.kind == CompletionKind::kThrow) return c;
                }
                return c;
            }
            case NodeKind::kObjectPattern: {
                if (v.is_nullish()) {
                    return vm_.throw_error("TypeError", "Cannot destructure null or undefined");
                }
                std::vector<std::string> used;
                for (const auto& p : pat->props) {
                    if (p.spread) {
                        Object* rest = vm_.new_object(vm_.builtins.object_proto);
                        Object* src = vm_.to_object(v, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                        auto copy_from = [&](Object* o) {
                            if (auto* ad = o->as_array()) {
                                for (size_t i = 0; i < ad->present.size(); ++i) {
                                    if (!ad->present[i]) continue;
                                    std::string k = std::to_string(i);
                                    if (std::find(used.begin(), used.end(), k) == used.end())
                                        vm_.define_own(rest, k, Property{ad->elems[i], nullptr, nullptr, kDefaultAttrs, false});
                                }
                            }
                            for (const auto& s : o->props.slots()) {
                                if (!s.prop.enumerable() || (!s.key.empty() && s.key[0] == '\x01')) continue;
                                if (std::find(used.begin(), used.end(), s.key) != used.end()) continue;
                                Value pv = vm_.get_prop(Value(o), s.key, c);
                                if (c.kind == CompletionKind::kThrow) return;
                                vm_.define_own(rest, s.key, Property{pv, nullptr, nullptr, kDefaultAttrs, false});
                            }
                        };
                        copy_from(src);
                        if (c.kind == CompletionKind::kThrow) return c;
                        c = bind_pattern(p.value, Value(rest), env, mode);
                        if (c.kind == CompletionKind::kThrow) return c;
                        continue;
                    }
                    std::string key = p.key;
                    if (p.computed) {
                        Completion kc = eval(p.key_expr, env);
                        if (kc.kind == CompletionKind::kThrow) return kc;
                        key = vm_.to_utf8(kc.value, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                    }
                    used.push_back(key);
                    Value pv = vm_.get_prop(v, key, c);
                    if (c.kind == CompletionKind::kThrow) return c;
                    c = bind_pattern(p.value, pv, env, mode);
                    if (c.kind == CompletionKind::kThrow) return c;
                }
                return c;
            }
            default:
                return vm_.throw_error("SyntaxError", "Unsupported binding pattern");
        }
    }

    // ---- Expressions ----

    Reference eval_member_ref(const Node* n, EnvObj* env, Completion& out) {
        Completion bc = eval(n->a, env);
        if (bc.kind == CompletionKind::kThrow) { out = bc; return {}; }
        const Value base = bc.value;
        if (base.is_nullish()) {
            out = vm_.throw_error("TypeError", "Cannot access property of null or undefined");
            return {};
        }
        if (n->flag) {
            Completion kc = eval(n->b, env);
            if (kc.kind == CompletionKind::kThrow) { out = kc; return {}; }
            Value prim = vm_.to_primitive(kc.value, true, out);
            if (out.kind == CompletionKind::kThrow) return {};
            return Reference{Reference::Kind::kProperty, nullptr, {}, base, vm_.to_utf8(prim, out)};
        }
        return Reference{Reference::Kind::kProperty, nullptr, {}, base, n->text};
    }

    Value eval_chain(const Node* n, EnvObj* env, Completion& out, bool& shorted) {
        if (n->kind == NodeKind::kMember) {
            Value base = (n->a->kind == NodeKind::kMember || n->a->kind == NodeKind::kCall) &&
                                 n->a->aux != "()"
                             ? eval_chain(n->a, env, out, shorted)
                             : [&]() -> Value {
                                 Completion cc = eval(n->a, env);
                                 if (cc.kind == CompletionKind::kThrow) out = cc;
                                 return cc.value;
                             }();
            if (out.kind == CompletionKind::kThrow) return {};
            if (shorted) return {};
            if (n->flag2 && base.is_nullish()) {
                shorted = true;
                return {};
            }
            if (base.is_nullish()) {
                out = vm_.throw_error("TypeError", "Cannot read properties of " +
                                                       std::string(base.is_null() ? "null" : "undefined"));
                return {};
            }
            if (n->flag) {
                Completion kc = eval(n->b, env);
                if (kc.kind == CompletionKind::kThrow) { out = kc; return {}; }
                return vm_.get_prop_v(base, kc.value, out);
            }
            return vm_.get_prop(base, n->text, out);
        }
        if (n->kind == NodeKind::kCall) {
            Value callee;
            Value this_arg;
            bool direct_eval = false;
            if (n->a->kind == NodeKind::kMember) {
                const Node* m = n->a;
                Value base = (m->a->kind == NodeKind::kMember || m->a->kind == NodeKind::kCall) &&
                                     m->a->aux != "()"
                                 ? eval_chain(m->a, env, out, shorted)
                                 : [&]() -> Value {
                                     Completion cc = eval(m->a, env);
                                     if (cc.kind == CompletionKind::kThrow) out = cc;
                                     return cc.value;
                                 }();
                if (out.kind == CompletionKind::kThrow) return {};
                if (shorted) return {};
                if (m->flag2 && base.is_nullish()) {
                    shorted = true;
                    return {};
                }
                if (base.is_nullish()) {
                    out = vm_.throw_error("TypeError", "Cannot read properties of null or undefined");
                    return {};
                }
                this_arg = base;
                if (m->flag) {
                    Completion kc = eval(m->b, env);
                    if (kc.kind == CompletionKind::kThrow) { out = kc; return {}; }
                    callee = vm_.get_prop_v(base, kc.value, out);
                } else {
                    callee = vm_.get_prop(base, m->text, out);
                }
                if (out.kind == CompletionKind::kThrow) return {};
            } else if (n->a->kind == NodeKind::kMember || n->a->kind == NodeKind::kCall) {
                if (n->a->aux != "()") {
                    callee = eval_chain(n->a, env, out, shorted);
                } else {
                    Completion cc = eval(n->a, env);
                    if (cc.kind == CompletionKind::kThrow) { out = cc; return {}; }
                    callee = cc.value;
                }
                if (out.kind == CompletionKind::kThrow || shorted) return {};
            } else if (n->a->kind == NodeKind::kIdentifier) {
                Reference r = resolve_identifier(n->a->text, env);
                callee = read_ref(r, out);
                if (out.kind == CompletionKind::kThrow) return {};
                if (r.kind == Reference::Kind::kEnv) {
                    for (EnvObj* e = r.env; e; e = e->parent) {
                        if (e->has_this) {
                            this_arg = e->this_value;
                            break;
                        }
                    }
                }
                direct_eval = n->a->text == "eval";
            } else {
                Completion cc = eval(n->a, env);
                if (cc.kind == CompletionKind::kThrow) { out = cc; return {}; }
                callee = cc.value;
            }
            if (n->flag && callee.is_nullish()) {  // fn?.()
                shorted = true;
                return {};
            }
            if (!callee.is_object() || !callee.as_object()->callable()) {
                std::string desc = n->a->kind == NodeKind::kIdentifier ? n->a->text : "expression";
                out = vm_.throw_error("TypeError", desc + " is not a function");
                return {};
            }
            std::vector<Value> args;
            if (!eval_args(n->list, env, args, out)) return {};
            if (direct_eval && n->a->aux != "()") {
                // Indirect/global eval of string source in global scope.
                if (!args.empty() && args[0].is_string()) {
                    EvalResult r = vm_.execute(args[0].u.string->utf8, "<eval>");
                    if (!r.ok) {
                        out = Completion::thrown(r.exception);
                        return {};
                    }
                    return r.value;
                }
                return args.empty() ? Value() : args[0];
            }
            return vm_.call(callee, this_arg, args, out);
        }
        Completion cc = eval(n, env);
        if (cc.kind == CompletionKind::kThrow) { out = cc; return {}; }
        return cc.value;
    }

    bool eval_args(const std::vector<Node*>& list, EnvObj* env, std::vector<Value>& out_args,
                   Completion& out) {
        for (const Node* a : list) {
            if (a && a->kind == NodeKind::kSpread) {
                Completion vc = eval(a->a, env);
                if (vc.kind == CompletionKind::kThrow) { out = vc; return false; }
                auto spread = vm_.iter_values(vc.value, out);
                if (out.kind == CompletionKind::kThrow) return false;
                out_args.insert(out_args.end(), spread.begin(), spread.end());
            } else {
                Completion vc = eval(a, env);
                if (vc.kind == CompletionKind::kThrow) { out = vc; return false; }
                out_args.push_back(vc.value);
            }
        }
        return true;
    }

    Value apply_binary(std::string_view op, Value a, Value b, Completion& out) {
        if (op == "+") {
            Value pa = vm_.to_primitive(a, false, out);
            if (out.kind == CompletionKind::kThrow) return {};
            Value pb = vm_.to_primitive(b, false, out);
            if (out.kind == CompletionKind::kThrow) return {};
            if (pa.is_string() || pb.is_string()) {
                std::string sa = vm_.to_utf8(pa, out);
                if (out.kind == CompletionKind::kThrow) return {};
                std::string sb = vm_.to_utf8(pb, out);
                if (out.kind == CompletionKind::kThrow) return {};
                if (sa.size() + sb.size() > vm_.limits().max_string_bytes) {
                    out = vm_.throw_error("RangeError", "string concatenation exceeds size limit");
                    return {};
                }
                return vm_.str_owned(sa + sb);
            }
            const double x = vm_.to_number(pa, out);
            if (out.kind == CompletionKind::kThrow) return {};
            const double y = vm_.to_number(pb, out);
            return Value(x + y);
        }
        if (op == "==" || op == "!=") {
            const bool eq = vm_.loose_equals(a, b, out);
            return Value(op == "==" ? eq : !eq);
        }
        if (op == "===" || op == "!==") {
            const bool eq = a.strict_equals(b);
            return Value(op == "===" ? eq : !eq);
        }
        if (op == "in") {
            const std::string k = vm_.to_utf8(a, out);
            if (out.kind == CompletionKind::kThrow) return {};
            return Value(vm_.has_prop(b, k, out));
        }
        if (op == "instanceof") {
            if (!b.is_object() || !b.as_object()->callable()) {
                out = vm_.throw_error("TypeError", "Right-hand side of 'instanceof' is not callable");
                return {};
            }
            Value custom = vm_.get_prop(b, kSymHasInstance, out);
            if (out.kind == CompletionKind::kThrow) return {};
            if (!custom.is_nullish()) {
                if (!custom.is_object() || !custom.as_object()->callable()) {
                    out = vm_.throw_error("TypeError", "Symbol.hasInstance is not a function");
                    return {};
                }
                return Value(vm_.to_boolean(vm_.call(custom, b, {a}, out)));
            }
            if (!a.is_object()) return Value(false);
            Value proto = vm_.get_prop(b, "prototype", out);
            if (out.kind == CompletionKind::kThrow) return {};
            if (!proto.is_object()) {
                out = vm_.throw_error("TypeError", "Function has non-object prototype in instanceof check");
                return {};
            }
            Object* target = proto.as_object();
            Object* cur = a.as_object()->prototype;
            // Unwrap bound constructors.
            Object* ctor = b.as_object();
            while (ctor->as_bound()) {
                if (ctor->as_bound()->target.is_object()) ctor = ctor->as_bound()->target.as_object();
                else break;
            }
            int guard = 0;
            while (cur && guard++ < 2048) {
                if (cur == target) return Value(true);
                cur = cur->prototype;
            }
            return Value(false);
        }
        if (op == "<" || op == ">" || op == "<=" || op == ">=") {
            Value pa = vm_.to_primitive(a, false, out);
            if (out.kind == CompletionKind::kThrow) return {};
            Value pb = vm_.to_primitive(b, false, out);
            if (out.kind == CompletionKind::kThrow) return {};
            if (pa.is_string() && pb.is_string()) {
                // Relational comparison uses left-first / right-first order per operator.
                const std::u16string ua = utf8_to_u16(pa.u.string->utf8);
                const std::u16string ub = utf8_to_u16(pb.u.string->utf8);
                if (op == "<") return Value(ua < ub);
                if (op == ">") return Value(ub < ua);
                if (op == "<=") return Value(!(ub < ua));
                return Value(!(ua < ub));
            }
            const double x = vm_.to_number(pa, out);
            if (out.kind == CompletionKind::kThrow) return {};
            const double y = vm_.to_number(pb, out);
            if (out.kind == CompletionKind::kThrow || std::isnan(x) || std::isnan(y)) return Value(false);
            if (op == "<") return Value(x < y);
            if (op == ">") return Value(x > y);
            if (op == "<=") return Value(x <= y);
            return Value(x >= y);
        }

        const double x = vm_.to_number(a, out);
        if (out.kind == CompletionKind::kThrow) return {};
        const double y = vm_.to_number(b, out);
        if (out.kind == CompletionKind::kThrow) return {};
        if (op == "-") return Value(x - y);
        if (op == "*") return Value(x * y);
        if (op == "/") return Value(x / y);
        if (op == "%") return Value(std::fmod(x, y));
        if (op == "**") return Value(std::pow(x, y));

        if (op == ">>>") {
            const uint32_t ux = vm_.to_uint32(a, out);
            const uint32_t sy = vm_.to_uint32(b, out) & 31u;
            return Value(static_cast<double>(ux >> sy));
        }
        const int32_t ix = vm_.to_int32(a, out);
        const int32_t iy = vm_.to_int32(b, out);
        if (op == "&") return Value(static_cast<double>(ix & iy));
        if (op == "|") return Value(static_cast<double>(ix | iy));
        if (op == "^") return Value(static_cast<double>(ix ^ iy));
        if (op == "<<") return Value(static_cast<double>(static_cast<int32_t>(
            static_cast<uint32_t>(ix) << (static_cast<uint32_t>(iy) & 31u))));
        if (op == ">>") return Value(static_cast<double>(ix >> (static_cast<uint32_t>(iy) & 31u)));
        out = vm_.throw_error("SyntaxError", "Unknown binary operator " + std::string(op));
        return {};
    }

    Completion eval(const Node* n, EnvObj* env) {
        if (!n) return Completion::normal();
        if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
        Completion c;
        switch (n->kind) {
            case NodeKind::kNumber: return Completion::normal(Value(n->number));
            case NodeKind::kString: return Completion::normal(vm_.str(n->text));
            case NodeKind::kBool: return Completion::normal(Value(n->number != 0.0));
            case NodeKind::kNull: return Completion::normal(Value(nullptr));
            case NodeKind::kUndefined: return Completion::normal();
            case NodeKind::kThis: return Completion::normal(find_lexical_this(env));
            case NodeKind::kIdentifier: {
                Reference r = resolve_identifier(n->text, env);
                Value v = read_ref(r, c);
                return c.kind == CompletionKind::kThrow ? c : Completion::normal(v);
            }
            case NodeKind::kTemplate: {
                std::string out;
                for (const Node* part : n->list) {
                    c = eval(part, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    const Value v = c.value;
                    if (part->kind == NodeKind::kString) out += part->text;
                    else {
                        out += vm_.to_utf8(v, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                    }
                    if (out.size() > vm_.limits().max_string_bytes)
                        return vm_.throw_error("RangeError", "template string exceeds size limit");
                }
                return Completion::normal(vm_.str_owned(std::move(out)));
            }
            case NodeKind::kRegex: {
                Object* re = vm_.new_object(vm_.builtins.regexp_proto, ObjKind::kRegExp);
                re->class_name = "RegExp";
                std::string err;
                auto compiled = compile_regexp(n->text, n->aux, err);
                if (!compiled) return vm_.throw_error("SyntaxError", "Invalid regular expression: " + err);
                re->data = RegExpData{n->text, n->aux, std::move(compiled)};
                vm_.define_own(re, "lastIndex", Property{Value(0.0), nullptr, nullptr, kWritable, false});
                return Completion::normal(Value(re));
            }
            case NodeKind::kArrayLiteral: {
                Object* arr = vm_.new_array();
                auto* ad = arr->as_array();
                for (const Node* el : n->list) {
                    if (!el) {
                        ad->elems.emplace_back();
                        ad->present.push_back(false);
                        continue;
                    }
                    if (el->kind == NodeKind::kSpread) {
                        c = eval(el->a, env);
                        if (c.kind == CompletionKind::kThrow) return c;
                        const Value v = c.value;
                        auto items = vm_.iter_values(v, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                        for (auto& it : items) {
                            ad->elems.push_back(it);
                            ad->present.push_back(true);
                        }
                    } else {
                        c = eval(el, env);
                        if (c.kind == CompletionKind::kThrow) return c;
                        ad->elems.push_back(c.value);
                        ad->present.push_back(true);
                    }
                    if (ad->elems.size() > vm_.limits().max_array_length)
                        return vm_.throw_error("RangeError", "array literal exceeds length limit");
                }
                return Completion::normal(Value(arr));
            }
            case NodeKind::kObjectLiteral: {
                Object* obj = vm_.new_object(vm_.builtins.object_proto);
                for (const auto& p : n->props) {
                    if (p.spread) {
                        c = eval(p.value, env);
                        if (c.kind == CompletionKind::kThrow) return c;
                        if (c.value.is_nullish()) continue;
                        Object* src = vm_.to_object(c.value, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                        if (auto* ad = src->as_array()) {
                            for (size_t i = 0; i < ad->present.size(); ++i) {
                                if (ad->present[i])
                                    vm_.set_prop(Value(obj), std::to_string(i), ad->elems[i], true, c);
                            }
                        }
                        for (const auto& s : src->props.slots()) {
                            if (!s.prop.enumerable() || (!s.key.empty() && s.key[0] == '\x01')) continue;
                            Value pv = vm_.get_prop(Value(src), s.key, c);
                            if (c.kind == CompletionKind::kThrow) return c;
                            vm_.set_prop(Value(obj), s.key, pv, true, c);
                            if (c.kind == CompletionKind::kThrow) return c;
                        }
                        continue;
                    }
                    std::string key = p.key;
                    if (p.computed) {
                        c = eval(p.key_expr, env);
                        if (c.kind == CompletionKind::kThrow) return c;
                        key = vm_.to_utf8(c.value, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                    }
                    c = eval(p.value, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    if (p.kind == PropKind::kGet || p.kind == PropKind::kSet) {
                        Property existing{};
                        if (const Property* old = obj->props.find(key)) existing = *old;
                        Property acc;
                        acc.accessor = true;
                        acc.attrs = kEnumerable | kConfigurable;
                        acc.getter = p.kind == PropKind::kGet ? c.value.as_object()
                                                             : (existing.accessor ? existing.getter : nullptr);
                        acc.setter = p.kind == PropKind::kSet ? c.value.as_object()
                                                             : (existing.accessor ? existing.setter : nullptr);
                        obj->props.set(key, acc);
                    } else {
                        vm_.define_own(obj, key, Property{c.value, nullptr, nullptr, kDefaultAttrs, false});
                    }
                }
                return Completion::normal(Value(obj));
            }
            case NodeKind::kFunction: {
                Value lex_this;
                bool has_lex = false;
                if (n->flag2) {
                    lex_this = find_lexical_this(env);
                    has_lex = true;
                }
                return Completion::normal(Value(vm_.make_function(n, env, lex_this, has_lex)));
            }
            case NodeKind::kMember:
            case NodeKind::kCall: {
                bool shorted = false;
                Value v = eval_chain(n, env, c, shorted);
                return c.kind == CompletionKind::kThrow ? c : Completion::normal(v);
            }
            case NodeKind::kNew: {
                c = eval(n->a, env);
                if (c.kind == CompletionKind::kThrow) return c;
                const Value ctor = c.value;
                std::vector<Value> args;
                if (!eval_args(n->list, env, args, c)) return c;
                Value v = vm_.construct(ctor, args, ctor, c);
                return c.kind == CompletionKind::kThrow ? c : Completion::normal(v);
            }
            case NodeKind::kUnary: {
                if (n->text == "typeof" && n->a->kind == NodeKind::kIdentifier) {
                    Reference r = resolve_identifier(n->a->text, env);
                    if (r.kind == Reference::Kind::kUnresolvable) return Completion::normal(vm_.str("undefined"));
                }
                if (n->text == "delete") {
                    if (n->a->kind == NodeKind::kMember) {
                        Reference r = eval_member_ref(n->a, env, c);
                        if (c.kind == CompletionKind::kThrow) return c;
                        const bool ok = vm_.delete_prop(r.base, r.key, c);
                        if (c.kind == CompletionKind::kThrow) vm_.take_exception();
                        return Completion::normal(Value(ok));
                    }
                    if (n->a->kind == NodeKind::kIdentifier) return Completion::normal(Value(false));
                    c = eval(n->a, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    return Completion::normal(Value(true));
                }
                c = eval(n->a, env);
                if (c.kind == CompletionKind::kThrow) return c;
                const Value v = c.value;
                if (n->text == "!") return Completion::normal(Value(!vm_.to_boolean(v)));
                if (n->text == "void") return Completion::normal();
                if (n->text == "typeof") {
                    const char* t = v.is_undefined()  ? "undefined"
                                    : v.is_bool()     ? "boolean"
                                    : v.is_number()   ? "number"
                                    : v.is_string()   ? "string"
                                    : v.is_null()     ? "object"
                                    : (v.as_object()->callable() ? "function" : "object");
                    return Completion::normal(vm_.str(t));
                }
                if (n->text == "+") return Completion::normal(Value(vm_.to_number(v, c)));
                if (n->text == "-") {
                    const double d = vm_.to_number(v, c);
                    return c.kind == CompletionKind::kThrow ? c : Completion::normal(Value(-d));
                }
                if (n->text == "~") {
                    const int32_t i = vm_.to_int32(v, c);
                    return c.kind == CompletionKind::kThrow ? c : Completion::normal(Value(static_cast<double>(~i)));
                }
                return vm_.throw_error("SyntaxError", "Unknown unary operator " + n->text);
            }
            case NodeKind::kUpdate: {
                Reference r = n->a->kind == NodeKind::kIdentifier
                                  ? resolve_identifier(n->a->text, env)
                                  : eval_member_ref(n->a, env, c);
                if (c.kind == CompletionKind::kThrow) return c;
                Value old = read_ref(r, c);
                if (c.kind == CompletionKind::kThrow) return c;
                const double num = vm_.to_number(old, c);
                if (c.kind == CompletionKind::kThrow) return c;
                const double next = n->text == "++" ? num + 1.0 : num - 1.0;
                write_ref(r, Value(next), c);
                if (c.kind == CompletionKind::kThrow) return c;
                return Completion::normal(Value(n->flag ? next : num));
            }
            case NodeKind::kBinary: {
                c = eval(n->a, env);
                if (c.kind == CompletionKind::kThrow) return c;
                const Value left = c.value;
                if (n->text == "&&") {
                    if (!vm_.to_boolean(left)) return Completion::normal(left);
                    return eval(n->b, env);
                }
                if (n->text == "||") {
                    if (vm_.to_boolean(left)) return Completion::normal(left);
                    return eval(n->b, env);
                }
                if (n->text == "?" "?") {
                    if (!left.is_nullish()) return Completion::normal(left);
                    return eval(n->b, env);
                }
                c = eval(n->b, env);
                if (c.kind == CompletionKind::kThrow) return c;
                const Value right = c.value;
                Value res = apply_binary(n->text, left, right, c);
                return c.kind == CompletionKind::kThrow ? c : Completion::normal(res);
            }
            case NodeKind::kConditional: {
                c = eval(n->a, env);
                if (c.kind == CompletionKind::kThrow) return c;
                return eval(vm_.to_boolean(c.value) ? n->b : n->c, env);
            }
            case NodeKind::kAssign: {
                if (n->text == "=" && n->a->kind != NodeKind::kIdentifier &&
                    n->a->kind != NodeKind::kMember) {
                    c = eval(n->b, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    const Value rhs = c.value;
                    c = bind_pattern(n->a, rhs, env, BindMode::kAssign);
                    return c.kind == CompletionKind::kThrow ? c : Completion::normal(rhs);
                }
                Reference r = n->a->kind == NodeKind::kIdentifier
                                  ? resolve_identifier(n->a->text, env)
                                  : eval_member_ref(n->a, env, c);
                if (c.kind == CompletionKind::kThrow) return c;
                if (n->text == "=") {
                    c = eval(n->b, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    write_ref(r, c.value, c);
                    return c.kind == CompletionKind::kThrow ? c : Completion::normal(c.value);
                }
                Value cur = read_ref(r, c);
                if (c.kind == CompletionKind::kThrow) return c;
                if (n->text == "&&=" && !vm_.to_boolean(cur)) return Completion::normal(cur);
                if (n->text == "||=" && vm_.to_boolean(cur)) return Completion::normal(cur);
                if (n->text == "?" "?=" && !cur.is_nullish()) return Completion::normal(cur);
                c = eval(n->b, env);
                if (c.kind == CompletionKind::kThrow) return c;
                Value result = c.value;
                if (n->text != "&&=" && n->text != "||=" && n->text != "?" "?=") {
                    const std::string bin = n->text.substr(0, n->text.size() - 1);
                    result = apply_binary(bin, cur, c.value, c);
                    if (c.kind == CompletionKind::kThrow) return c;
                }
                write_ref(r, result, c);
                return c.kind == CompletionKind::kThrow ? c : Completion::normal(result);
            }
            case NodeKind::kSequence: {
                Value last;
                for (const Node* e : n->list) {
                    c = eval(e, env);
                    if (c.kind == CompletionKind::kThrow) return c;
                    last = c.value;
                }
                return Completion::normal(last);
            }
            case NodeKind::kAssignPattern: {
                c = eval(n->a, env);
                if (c.kind == CompletionKind::kThrow || !c.value.is_undefined()) return c;
                return eval(n->b, env);
            }
            default:
                return vm_.throw_error("SyntaxError", "Unexpected statement node in expression");
        }
    }

    // ---- Statements ----

    Completion run_statements(const std::vector<Node*>& stmts, EnvObj* env) {
        Value last;
        for (const Node* s : stmts) {
            Completion c = exec(s, env, "");
            if (c.is_abrupt()) return c;
            if (!c.value.is_undefined()) last = c.value;
        }
        return Completion::normal(last);
    }

    Completion eval_expr_checked(const Node* e, EnvObj* env) { return eval(e, env); }

    Completion exec(const Node* s, EnvObj* env, std::string_view label) {
        if (!s) return Completion::normal();
        if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
        switch (s->kind) {
            case NodeKind::kEmpty: return Completion::normal();
            case NodeKind::kProgram: return run_program(s, env);
            case NodeKind::kBlock: {
                EnvObj* benv = vm_.new_env(env, false);
                declare_lexicals(s, benv);
                // Annex B: hoist block-level function declarations on block entry.
                for (const Node* st : s->list) {
                    if (is_function_decl(st)) {
                        Object* fn = vm_.make_function(st->a, benv);
                        auto it = benv->vars.find(st->a->text);
                        if (it != benv->vars.end()) it->second = EnvObj::Binding{Value(fn), false, true, false};
                        else benv->vars[st->a->text] = EnvObj::Binding{Value(fn), false, true, false};
                    }
                }
                return run_statements(s->list, benv);
            }
            case NodeKind::kExprStmt: return eval_expr_checked(s->a, env);
            case NodeKind::kVarDecl: {
                BindMode mode = s->text == "const" ? BindMode::kConst
                                : s->text == "let" ? BindMode::kLet
                                                   : BindMode::kVar;
                EnvObj* target = env;
                if (mode == BindMode::kVar) {
                    while (target->parent && !target->function_scope) target = target->parent;
                }
                for (size_t i = 0; i < s->list.size(); ++i) {
                    Value init;
                    if (s->list2[i]) {
                        Completion ic = eval_expr_checked(s->list2[i], env);
                        if (ic.kind == CompletionKind::kThrow) return ic;
                        init = ic.value;
                    }
                    Completion bc = bind_pattern(s->list[i], init, target, mode);
                    if (bc.kind == CompletionKind::kThrow) return bc;
                }
                return Completion::normal();
            }
            case NodeKind::kFunctionDecl:
                return Completion::normal();  // already hoisted
            case NodeKind::kIf: {
                Completion t = eval_expr_checked(s->a, env);
                if (t.kind == CompletionKind::kThrow) return t;
                if (vm_.to_boolean(t.value)) return exec(s->b, env, label);
                if (s->c) return exec(s->c, env, label);
                return Completion::normal();
            }
            case NodeKind::kWhile: {
                while (true) {
                    if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
                    Completion t = eval_expr_checked(s->a, env);
                    if (t.kind == CompletionKind::kThrow) return t;
                    if (!vm_.to_boolean(t.value)) break;
                    Completion b = exec(s->b, env, label);
                    if (loop_exit(b, label)) return b;
                }
                return Completion::normal();
            }
            case NodeKind::kDoWhile: {
                do {
                    if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
                    Completion b = exec(s->a, env, label);
                    if (loop_exit(b, label)) return b;
                    Completion t = eval_expr_checked(s->b, env);
                    if (t.kind == CompletionKind::kThrow) return t;
                    if (!vm_.to_boolean(t.value)) break;
                } while (true);
                return Completion::normal();
            }
            case NodeKind::kFor: {
                EnvObj* lenv = env;
                if (s->a && s->a->kind == NodeKind::kVarDecl && s->a->text != "var") {
                    lenv = vm_.new_env(env, false);
                    Node fake_block;
                    fake_block.list = {s->a};
                    declare_lexicals(&fake_block, lenv);
                }
                if (s->a) {
                    Completion ic = s->a->kind == NodeKind::kVarDecl ? exec(s->a, lenv, label)
                                                                    : eval_expr_checked(s->a, lenv);
                    if (ic.is_abrupt()) return ic;
                }
                while (true) {
                    if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
                    if (s->b) {
                        Completion t = eval_expr_checked(s->b, lenv);
                        if (t.kind == CompletionKind::kThrow) return t;
                        if (!vm_.to_boolean(t.value)) break;
                    }
                    Completion b = exec(s->d, lenv, label);
                    if (loop_exit(b, label)) return b;
                    if (s->c) {
                        Completion u = eval_expr_checked(s->c, lenv);
                        if (u.kind == CompletionKind::kThrow) return u;
                    }
                }
                return Completion::normal();
            }
            case NodeKind::kForInOf: {
                Completion rv = eval_expr_checked(s->b, env);
                if (rv.kind == CompletionKind::kThrow) return rv;
                Completion c;
                std::vector<Value> items = s->text == "of" ? vm_.iter_values(rv.value, c)
                                                           : vm_.iter_keys(rv.value, c);
                if (c.kind == CompletionKind::kThrow) return c;
                for (const Value& item : items) {
                    if (!vm_.consume_step()) return Completion::thrown(vm_.take_exception());
                    EnvObj* iter_env = env;
                    if (s->a->kind == NodeKind::kVarDecl) {
                        const Node* decl = s->a;
                        const bool is_var = decl->text == "var";
                        if (!is_var) iter_env = vm_.new_env(env, false);
                        EnvObj* target = iter_env;
                        if (is_var) {
                            while (target->parent && !target->function_scope) target = target->parent;
                        }
                        const BindMode bm = is_var ? BindMode::kVar
                                            : decl->text == "const" ? BindMode::kConst
                                                                    : BindMode::kLet;
                        c = bind_pattern(decl->list[0], item, target, bm);
                    } else {
                        c = bind_pattern(s->a, item, env, BindMode::kAssign);
                    }
                    if (c.kind == CompletionKind::kThrow) return c;
                    Completion b = exec(s->c, iter_env, label);
                    if (loop_exit(b, label)) return b;
                }
                return Completion::normal();
            }
            case NodeKind::kReturn: {
                if (!s->a) return Completion::ret({});
                Completion v = eval_expr_checked(s->a, env);
                if (v.kind == CompletionKind::kThrow) return v;
                return Completion::ret(v.value);
            }
            case NodeKind::kThrow: {
                Completion v = eval_expr_checked(s->a, env);
                if (v.kind == CompletionKind::kThrow) return v;
                return Completion::thrown(v.value);
            }
            case NodeKind::kBreak:
                return {CompletionKind::kBreak, {}, s->text};
            case NodeKind::kContinue:
                return {CompletionKind::kContinue, {}, s->text};
            case NodeKind::kLabeled: {
                Completion c = exec(s->a, env, s->text);
                if (c.kind == CompletionKind::kBreak &&
                    (c.label.empty() || c.label == s->text)) {
                    return Completion::normal(c.value);
                }
                return c;
            }
            case NodeKind::kSwitch: {
                Completion dv = eval_expr_checked(s->a, env);
                if (dv.kind == CompletionKind::kThrow) return dv;
                EnvObj* senv = vm_.new_env(env, false);
                int matched = -1;
                int def_idx = -1;
                for (size_t i = 0; i < s->list.size(); ++i) {
                    const Node* cs = s->list[i];
                    if (!cs->a) {
                        def_idx = static_cast<int>(i);
                        continue;
                    }
                    Completion cv = eval_expr_checked(cs->a, senv);
                    if (cv.kind == CompletionKind::kThrow) return cv;
                    if (matched < 0 && dv.value.strict_equals(cv.value)) matched = static_cast<int>(i);
                }
                if (matched < 0) matched = def_idx;
                if (matched < 0) return Completion::normal();
                for (size_t i = static_cast<size_t>(matched); i < s->list.size(); ++i) {
                    Completion c = run_statements(s->list[i]->list, senv);
                    if (c.kind == CompletionKind::kBreak && (c.label.empty() || c.label == label))
                        return Completion::normal(c.value);
                    if (c.is_abrupt()) return c;
                }
                return Completion::normal();
            }
            case NodeKind::kTry: {
                Completion c = exec(s->a, env, label);
                if (c.kind == CompletionKind::kThrow && s->c) {
                    vm_.take_exception();  // exception is being handled by this catch clause
                    EnvObj* cenv = vm_.new_env(env, false);
                    if (s->b) {
                        Completion bc = bind_pattern(s->b, c.value, cenv, BindMode::kLet);
                        if (bc.kind == CompletionKind::kThrow) c = bc;
                        else c = exec(s->c, cenv, label);
                    } else {
                        c = exec(s->c, cenv, label);
                    }
                }
                if (s->d) {
                    Completion fc = exec(s->d, env, label);
                    if (fc.is_abrupt()) return fc;  // finally overrides return/break/continue/throw
                }
                return c;
            }
            default:
                return eval_expr_checked(s, env);
        }
    }

    // Returns true if loop should stop (`return`/`throw`/outer jump); converts inner break to normal.
    static bool loop_exit(Completion& c, std::string_view label) {
        if (!c.is_abrupt()) return false;
        if (c.kind == CompletionKind::kBreak && (c.label.empty() || c.label == label)) {
            c = Completion::normal(c.value);
            return true;
        }
        if (c.kind == CompletionKind::kContinue && (c.label.empty() || c.label == label)) {
            c = Completion::normal();
            return false;
        }
        return true;
    }
};

}  // namespace

Completion interpret_call(Vm& vm, Object* fn, Value this_val, const std::vector<Value>& args,
                          Value new_target, bool is_construct) {
    return Interpreter(vm).call_user(fn, this_val, args, new_target, is_construct);
}

Completion interpret_program(Vm& vm, const Node* program, EnvObj* env) {
    return Interpreter(vm).run_program(program, env);
}

}  // namespace toy::js

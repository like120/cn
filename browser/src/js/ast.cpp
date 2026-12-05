#include "toy/js/ast.hpp"

#include <functional>
#include <set>
#include <unordered_set>

namespace toy::js {

namespace {

bool is_short_circuit(std::string_view op) {
    return op == "&&" || op == "||" || op == "??";
}

}  // namespace

bool contains_await(const Node* n) {
    if (!n) return false;
    if (n->kind == NodeKind::kFunction) return false;  // nested functions have their own async scope
    if (n->kind == NodeKind::kAwait) return true;
    if (contains_await(n->a) || contains_await(n->b) || contains_await(n->c) || contains_await(n->d))
        return true;
    for (const Node* c : n->list) {
        if (contains_await(c)) return true;
    }
    for (const Node* c : n->list2) {
        if (contains_await(c)) return true;
    }
    for (const auto& p : n->props) {
        if (contains_await(p.key_expr) || contains_await(p.value)) return true;
    }
    return false;
}

namespace {

// Continuation is represented as a zero-argument arrow-function AST node `() => { ... }`.
struct Lowerer {
    explicit Lowerer(AstArena& a) : arena(a) {}
    AstArena& arena;
    std::string error;
    int counter = 0;
    // Abrupt-completion targets (overridden by try/finally).
    Node* return_target = nullptr;   // null => direct `return __resolve__(v)`
    Node* throw_target = nullptr;    // null => raw throw (rejects async promise)
    Node* break_target = nullptr;    // null => syntax error on unlabelled break
    Node* continue_target = nullptr; // null => syntax error on unlabelled continue
    std::string break_label;
    std::string continue_label;
    std::vector<std::string> hoisted_vars;

    Node* mk(NodeKind k, uint32_t line = 1) { return arena.make(k, line); }
    std::string fresh(std::string_view prefix = "__toy") {
        return std::string(prefix) + std::to_string(counter++);
    }

    Node* id(std::string name, uint32_t line = 1) {
        Node* n = mk(NodeKind::kIdentifier, line);
        n->text = std::move(name);
        return n;
    }

    Node* str(std::string s, uint32_t line = 1) {
        Node* n = mk(NodeKind::kString, line);
        n->text = std::move(s);
        return n;
    }

    Node* undefined(uint32_t line = 1) {
        Node* n = mk(NodeKind::kIdentifier, line);
        n->text = "undefined";
        return n;
    }

    Node* block(std::vector<Node*> stmts, uint32_t line = 1) {
        Node* b = mk(NodeKind::kBlock, line);
        b->list = std::move(stmts);
        return b;
    }

    Node* expr_stmt(Node* e, uint32_t line = 1) {
        Node* s = mk(NodeKind::kExprStmt, line);
        s->a = e;
        return s;
    }

    Node* call(Node* callee, std::vector<Node*> args, uint32_t line = 1) {
        Node* c = mk(NodeKind::kCall, line);
        c->a = callee;
        c->list = std::move(args);
        return c;
    }

    Node* ret(Node* val = nullptr, uint32_t line = 1) {
        Node* r = mk(NodeKind::kReturn, line);
        r->a = val;
        return r;
    }

    Node* assign(Node* lhs, Node* rhs, uint32_t line = 1) {
        Node* a = mk(NodeKind::kAssign, line);
        a->text.assign(1, '=');  // avoids GCC 12 -O3 -Wrestrict false positive on const char* assign
        a->a = lhs;
        a->b = rhs;
        return a;
    }

    Node* let_one(std::string name, Node* init, uint32_t line = 1, bool is_const = false) {
        Node* d = mk(NodeKind::kVarDecl, line);
        d->text = is_const ? "const" : "let";
        d->list.push_back(id(std::move(name), line));
        d->list2.push_back(init);
        return d;
    }

    Node* throw_stmt(Node* v, uint32_t line = 1) {
        Node* t = mk(NodeKind::kThrow, line);
        t->a = v;
        return t;
    }

    // `() => { body... }`
    Node* thunk(std::vector<Node*> body, uint32_t line = 1) {
        Node* fn = mk(NodeKind::kFunction, line);
        fn->flag2 = true;  // arrow (lexical this)
        fn->a = block(std::move(body), line);
        return fn;
    }

    // `() => { return k(); }` or empty thunk if k == nullptr
    std::vector<Node*> call_cont(Node* k, uint32_t line = 1) {
        if (!k) return {};
        return {ret(call(k, {}, line), line)};
    }

    Node* rethrow_check(std::string err_flag, std::string val_name, uint32_t line) {
        Node* iff = mk(NodeKind::kIf, line);
        iff->a = id(err_flag, line);
        iff->b = throw_stmt(id(val_name, line), line);
        return iff;
    }

    // Emits: return __toyAwait(awaited_expr, (__v, __isErr) => { if (__isErr) throw __v; <body(__v)> })
    Node* emit_await(Node* awaited, std::function<std::vector<Node*>(Node*)> body, uint32_t line) {
        const std::string v = fresh("__v");
        const std::string e = fresh("__isErr");
        auto cont_body = body(id(v, line));
        if (throw_target) {
            Node* iff = mk(NodeKind::kIf, line);
            iff->a = id(e, line);
            iff->b = block({ret(call(throw_target, {id(v, line)}, line), line)}, line);
            cont_body.insert(cont_body.begin(), iff);
        } else {
            cont_body.insert(cont_body.begin(), rethrow_check(e, v, line));
        }
        Node* fn = mk(NodeKind::kFunction, line);
        fn->flag2 = true;
        fn->list = {id(v, line), id(e, line)};
        fn->a = block(std::move(cont_body), line);
        return ret(call(id("__toyAwait", line), {awaited, fn}, line), line);
    }

    // Hoists awaited subexpressions left-to-right into temporaries, then invokes `finish(clean_expr)`.
    // Preserves JS evaluation order for binary/member/call operands.
    std::vector<Node*> anf(Node* e, std::function<std::vector<Node*>(Node*)> finish, uint32_t line) {
        if (!contains_await(e)) return finish(e);
        if (!e) {
            error = "invalid empty awaited expression";
            return {};
        }
        if (e->kind == NodeKind::kAwait) {
            return {emit_await(e->a, [this, finish, line](Node* v) { return finish(v); }, line)};
        }
        // Logical / conditional: branch so awaited RHS is only evaluated when reached.
        if (e->kind == NodeKind::kConditional) {
            const std::string out = fresh("__c");
            auto then_b = anf(e->b, [&, out, line](Node* v) {
                auto s = lower_expr_to_var(out, v, line);
                return s;
            }, line);
            auto else_b = anf(e->c, [&, out, line](Node* v) {
                return lower_expr_to_var(out, v, line);
            }, line);
            // `finish` runs after the branch inside both arms.
            auto wrap_arm = [&](std::vector<Node*> arm) {
                Node* more = thunk(finish(id(out, line)), line);
                return lower_list(std::move(arm), more);
            };
            Node* iff = mk(NodeKind::kIf, line);
            iff->a = e->a;
            iff->b = block(wrap_arm(std::move(then_b)), line);
            iff->c = block(wrap_arm(std::move(else_b)), line);
            return {let_one(out, nullptr, line), iff};
        }
        if (e->kind == NodeKind::kBinary && is_short_circuit(e->text)) {
            // (a && b) / (a || b) / (a ?? b): only RHS may contain await (LHS containing await was
            // already an kAwait or conditional; normalize LHS first if needed).
            const std::string lhs_name = fresh("__sc");
            const std::string out = fresh("__sco");
            auto after_lhs = [&, lhs_name, out, line, op = e->text, rhs = e->b](Node* lv) {
                Node* iff = mk(NodeKind::kIf, line);
                Node* take_rhs = id(lhs_name, line);
                if (op == "&&") take_rhs = lv;
                else if (op == "||") {
                    take_rhs = mk(NodeKind::kUnary, line);
                    take_rhs->text = "!";
                    take_rhs->a = lv;
                } else {
                    // a ?? b -> (a === null || a === undefined)
                    Node* eq1 = mk(NodeKind::kBinary, line);
                    eq1->text = "===";
                    eq1->a = lv;
                    eq1->b = mk(NodeKind::kNull, line);
                    Node* eq2 = mk(NodeKind::kBinary, line);
                    eq2->text = "===";
                    eq2->a = lv;
                    eq2->b = undefined(line);
                    take_rhs = mk(NodeKind::kBinary, line);
                    take_rhs->text = "||";
                    take_rhs->a = eq1;
                    take_rhs->b = eq2;
                }
                iff->a = take_rhs;
                auto rhs_stmts = anf(rhs, [&, out, line](Node* rv) {
                    return lower_expr_to_var(out, rv, line);
                }, line);
                auto finish_tail = thunk(finish(id(out, line)), line);
                iff->b = block(lower_list(std::move(rhs_stmts), finish_tail), line);
                std::vector<Node*> else_stmts = {expr_stmt(assign(id(out, line), id(lhs_name, line), line), line)};
                auto else_more = lower_list(std::move(else_stmts), finish_tail);
                iff->c = block(std::move(else_more), line);
                return std::vector<Node*>{iff};
            };
            std::vector<Node*> pre = {let_one(out, nullptr, line)};
            auto lhs_seq = anf(e->a, [&, lhs_name, after_lhs, line](Node* lv) {
                std::vector<Node*> s = {let_one(lhs_name, lv, line)};
                auto tail = after_lhs(id(lhs_name, line));
                s.insert(s.end(), tail.begin(), tail.end());
                return s;
            }, line);
            pre.insert(pre.end(), lhs_seq.begin(), lhs_seq.end());
            return pre;
        }

        // Generic left-to-right child normalization over expression fields.
        // Supported expression forms: unary/update/binary/assign/member/call/new/template/array/object/sequence.
        // Build a cloned node whose awaited direct children are normalized left-to-right.
        std::function<std::vector<Node*>(const std::vector<Node*>&, size_t, Node*,
                                         std::function<std::vector<Node*>(Node*)>)> seq_children;
        seq_children = [&](const std::vector<Node*>& children, size_t idx, Node* rebuilt,
                           std::function<std::vector<Node*>(Node*)> done) -> std::vector<Node*> {
            if (idx == children.size()) return done(rebuilt);
            Node* orig = children[idx];
            return anf(orig, [&, idx, rebuilt, done](Node* val) {
                Node** slot = clone_slot(rebuilt, idx);
                *slot = val;
                return seq_children(children, idx + 1, rebuilt, done);
            }, line);
        };

        // Collect direct expression children in evaluation order.
        std::vector<Node*> kids = direct_children(e);
        if (kids.empty()) {
            error = "unsupported expression form containing await";
            return {};
        }
        Node* shell = shallow_clone(e);
        return seq_children(kids, 0, shell, finish);
    }

    std::vector<Node*> direct_children(Node* e) {
        switch (e->kind) {
            case NodeKind::kUnary:
            case NodeKind::kUpdate:
            case NodeKind::kSpread:
                return {e->a};
            case NodeKind::kBinary:
            case NodeKind::kAssign:
                return {e->a, e->b};
            case NodeKind::kMember:
                return e->flag ? std::vector<Node*>{e->a, e->b} : std::vector<Node*>{e->a};
            case NodeKind::kCall:
            case NodeKind::kNew: {
                std::vector<Node*> v = {e->a};
                v.insert(v.end(), e->list.begin(), e->list.end());
                return v;
            }
            case NodeKind::kSequence:
            case NodeKind::kTemplate:
            case NodeKind::kArrayLiteral:
                return e->list;
            case NodeKind::kObjectLiteral: {
                std::vector<Node*> v;
                for (const auto& p : e->props) {
                    if (p.computed) v.push_back(p.key_expr);
                    v.push_back(p.value);
                }
                return v;
            }
            default:
                return {};
        }
    }

    Node* shallow_clone(Node* e) {
        Node* n = mk(e->kind, e->line);
        n->text = e->text;
        n->aux = e->aux;
        n->number = e->number;
        n->flag = e->flag;
        n->flag2 = e->flag2;
        n->a = e->a;
        n->b = e->b;
        n->c = e->c;
        n->list = e->list;
        n->props = e->props;
        return n;
    }

    Node** clone_slot(Node* n, size_t idx) {
        switch (n->kind) {
            case NodeKind::kUnary:
            case NodeKind::kUpdate:
            case NodeKind::kSpread:
                return &n->a;
            case NodeKind::kBinary:
            case NodeKind::kAssign:
                return idx == 0 ? &n->a : &n->b;
            case NodeKind::kMember:
                return idx == 0 ? &n->a : &n->b;
            case NodeKind::kCall:
            case NodeKind::kNew:
                return idx == 0 ? &n->a : &n->list[idx - 1];
            case NodeKind::kSequence:
            case NodeKind::kTemplate:
            case NodeKind::kArrayLiteral:
                return &n->list[idx];
            case NodeKind::kObjectLiteral: {
                size_t cur = 0;
                for (auto& p : n->props) {
                    if (p.computed) {
                        if (cur == idx) return &p.key_expr;
                        ++cur;
                    }
                    if (cur == idx) return &p.value;
                    ++cur;
                }
                return &n->a;
            }
            default:
                return &n->a;
        }
    }

    std::vector<Node*> lower_expr_to_var(const std::string& name, Node* rhs, uint32_t line) {
        if (!contains_await(rhs)) return {expr_stmt(assign(id(name, line), rhs, line), line)};
        return anf(rhs, [&, name, line](Node* v) {
            return std::vector<Node*>{expr_stmt(assign(id(name, line), v, line), line)};
        }, line);
    }

    void collect_vars(const Node* n) {
        if (!n || n->kind == NodeKind::kFunction) return;
        if (n->kind == NodeKind::kVarDecl && n->text == "var") {
            for (const Node* pat : n->list) collect_pattern_names(pat);
        }
        if (n->kind == NodeKind::kFunctionDecl && n->a) {
            hoisted_vars.push_back(n->a->text);
        }
        collect_vars(n->a);
        collect_vars(n->b);
        collect_vars(n->c);
        collect_vars(n->d);
        for (const Node* c : n->list) collect_vars(c);
        for (const Node* c : n->list2) collect_vars(c);
        for (const auto& p : n->props) {
            collect_vars(p.key_expr);
            collect_vars(p.value);
        }
    }

    void collect_pattern_names(const Node* pat) {
        if (!pat) return;
        switch (pat->kind) {
            case NodeKind::kIdentifier:
                hoisted_vars.push_back(pat->text);
                break;
            case NodeKind::kAssignPattern:
            case NodeKind::kRest:
                collect_pattern_names(pat->a);
                collect_pattern_names(pat->b);
                break;
            case NodeKind::kArrayPattern:
                for (const Node* c : pat->list) collect_pattern_names(c);
                break;
            case NodeKind::kObjectPattern:
                for (const auto& p : pat->props) collect_pattern_names(p.value);
                break;
            default:
                break;
        }
    }

    // True if a statement cannot be copied verbatim into a CPS continuation: it awaits, returns,
    // jumps to an outer CPS loop/switch target, or declares a hoisted `var`.
    bool needs_lowering(const Node* n, bool in_sync_loop = false, bool in_sync_breakable = false) const {
        if (!n) return false;
        if (n->kind == NodeKind::kFunction) return false;
        switch (n->kind) {
            case NodeKind::kAwait:
            case NodeKind::kReturn:
                return true;
            case NodeKind::kBreak:
                if (!n->text.empty()) return break_target && n->text == break_label;
                return !in_sync_breakable && break_target != nullptr;
            case NodeKind::kContinue:
                if (!n->text.empty()) return continue_target && n->text == continue_label;
                return !in_sync_loop && continue_target != nullptr;
            case NodeKind::kWhile:
                if (needs_lowering(n->a)) return true;
                return needs_lowering(n->b, true, true);
            case NodeKind::kDoWhile:
                if (needs_lowering(n->b)) return true;
                return needs_lowering(n->a, true, true);
            case NodeKind::kFor:
                if (needs_lowering(n->a) || needs_lowering(n->b) || needs_lowering(n->c)) return true;
                return needs_lowering(n->d, true, true);
            case NodeKind::kForInOf:
                if (needs_lowering(n->b)) return true;
                return needs_lowering(n->c, true, true);
            case NodeKind::kSwitch:
                if (needs_lowering(n->a)) return true;
                for (const Node* cs : n->list) {
                    if (needs_lowering(cs->a)) return true;
                    for (const Node* st : cs->list) {
                        if (needs_lowering(st, in_sync_loop, true)) return true;
                    }
                }
                return false;
            default:
                break;
        }
        if (needs_lowering(n->a, in_sync_loop, in_sync_breakable) ||
            needs_lowering(n->b, in_sync_loop, in_sync_breakable) ||
            needs_lowering(n->c, in_sync_loop, in_sync_breakable) ||
            needs_lowering(n->d, in_sync_loop, in_sync_breakable)) return true;
        for (const Node* c : n->list) {
            if (needs_lowering(c, in_sync_loop, in_sync_breakable)) return true;
        }
        for (const Node* c : n->list2) {
            if (needs_lowering(c, in_sync_loop, in_sync_breakable)) return true;
        }
        for (const auto& p : n->props) {
            if (needs_lowering(p.key_expr, in_sync_loop, in_sync_breakable) ||
                needs_lowering(p.value, in_sync_loop, in_sync_breakable)) return true;
        }
        return false;
    }

    // In-place rewrite of await-free subtrees placed inside async bodies / continuations:
    // `var x = e` assigns the hoisted binding; `return` settles the async promise and exits the
    // current continuation arrow; break/continue crossing into a CPS loop call its continuation.
    Node* rewrite_sync(Node* n, int sync_loop = 0, int sync_breakable = 0) {
        if (!n) return n;
        const uint32_t line = n->line;
        if (n->kind == NodeKind::kFunction) return n;
        if (n->kind == NodeKind::kReturn) {
            return lower_abrupt(n);
        }
        if (n->kind == NodeKind::kThrow && throw_target) {
            Node* tv = n->a;
            n->kind = NodeKind::kReturn;
            n->a = call(throw_target, {tv}, line);
            return n;
        }
        if (n->kind == NodeKind::kVarDecl && n->text == "var") {
            std::vector<Node*> out;
            rewrite_hoisted_var_decl(n, out);
            if (out.empty()) return mk(NodeKind::kEmpty, line);
            if (out.size() == 1) return out[0];
            return block(std::move(out), line);
        }
        if (n->kind == NodeKind::kBreak &&
            ((!n->text.empty() && break_target && n->text == break_label) ||
             (n->text.empty() && sync_breakable == 0 && break_target))) {
            return lower_abrupt(n);
        }
        if (n->kind == NodeKind::kContinue &&
            ((!n->text.empty() && continue_target && n->text == continue_label) ||
             (n->text.empty() && sync_loop == 0 && continue_target))) {
            return lower_abrupt(n);
        }
        if (n->kind == NodeKind::kWhile) {
            n->a = rewrite_sync(n->a, sync_loop, sync_breakable);
            n->b = rewrite_sync(n->b, sync_loop + 1, sync_breakable + 1);
            return n;
        }
        if (n->kind == NodeKind::kDoWhile) {
            n->a = rewrite_sync(n->a, sync_loop + 1, sync_breakable + 1);
            n->b = rewrite_sync(n->b, sync_loop, sync_breakable);
            return n;
        }
        if (n->kind == NodeKind::kFor) {
            n->a = rewrite_sync(n->a, sync_loop, sync_breakable);
            n->b = rewrite_sync(n->b, sync_loop, sync_breakable);
            n->c = rewrite_sync(n->c, sync_loop, sync_breakable);
            n->d = rewrite_sync(n->d, sync_loop + 1, sync_breakable + 1);
            return n;
        }
        if (n->kind == NodeKind::kForInOf) {
            n->b = rewrite_sync(n->b, sync_loop, sync_breakable);
            n->c = rewrite_sync(n->c, sync_loop + 1, sync_breakable + 1);
            return n;
        }
        if (n->kind == NodeKind::kSwitch) {
            n->a = rewrite_sync(n->a, sync_loop, sync_breakable);
            for (Node* cs : n->list) {
                cs->a = rewrite_sync(cs->a, sync_loop, sync_breakable);
                for (Node*& st : cs->list) st = rewrite_sync(st, sync_loop, sync_breakable + 1);
            }
            return n;
        }
        n->a = rewrite_sync(n->a, sync_loop, sync_breakable);
        n->b = rewrite_sync(n->b, sync_loop, sync_breakable);
        n->c = rewrite_sync(n->c, sync_loop, sync_breakable);
        n->d = rewrite_sync(n->d, sync_loop, sync_breakable);
        for (Node*& c : n->list) c = rewrite_sync(c, sync_loop, sync_breakable);
        for (Node*& c : n->list2) c = rewrite_sync(c, sync_loop, sync_breakable);
        for (auto& p : n->props) {
            p.key_expr = rewrite_sync(p.key_expr, sync_loop, sync_breakable);
            p.value = rewrite_sync(p.value, sync_loop, sync_breakable);
        }
        return n;
    }

    // Lowers a sequence of statements, appending `k()` when the sequence completes normally.
    std::vector<Node*> lower_list(const std::vector<Node*>& stmts, Node* k) {
        return lower_from(stmts, 0, k);
    }

    std::vector<Node*> lower_from(const std::vector<Node*>& stmts, size_t i, Node* k) {
        if (!error.empty()) return {};
        // Keep contiguous synchronous runs verbatim for zero overhead on non-async paths.
        std::vector<Node*> out;
        size_t j = i;
        while (j < stmts.size() && !needs_lowering(stmts[j])) {
            Node* s = stmts[j];
            const bool abrupt = s->kind == NodeKind::kReturn || s->kind == NodeKind::kBreak ||
                                s->kind == NodeKind::kContinue;
            if (s->kind == NodeKind::kFunctionDecl) {
                // Hoisted to async function entry.
            } else {
                out.push_back(rewrite_sync(s));
            }
            if (abrupt) return out;
            ++j;
        }
        if (j == stmts.size()) {
            auto tail = call_cont(k, j > 0 ? stmts[j - 1]->line : 1);
            out.insert(out.end(), tail.begin(), tail.end());
            return out;
        }
        Node* rest_k = thunk(lower_from(stmts, j + 1, k), stmts[j]->line);
        auto lowered = lower_stmt(stmts[j], rest_k);
        out.insert(out.end(), lowered.begin(), lowered.end());
        return out;
    }

    void rewrite_hoisted_var_decl(Node* decl, std::vector<Node*>& out) {
        for (size_t idx = 0; idx < decl->list.size(); ++idx) {
            Node* init = decl->list2[idx];
            if (!init) continue;
            if (decl->list[idx]->kind == NodeKind::kIdentifier) {
                out.push_back(expr_stmt(assign(decl->list[idx], init, decl->line), decl->line));
            } else {
                // Destructuring var: assign to hidden temp pattern via let (names hoisted).
                Node* d = mk(NodeKind::kVarDecl, decl->line);
                d->text = "let";
                d->list.push_back(decl->list[idx]);
                d->list2.push_back(init);
                out.push_back(d);
            }
        }
    }

    Node* lower_abrupt(Node* s) {
        const uint32_t line = s->line;
        if (s->kind == NodeKind::kReturn) {
            Node* val = s->a ? s->a : undefined(line);
            if (return_target) {
                // return_target is a 1-arg function receiving the return value.
                return ret(call(return_target, {val}, line), line);
            }
            return ret(call(id("__resolve__", line), {val}, line), line);
        }
        if (s->kind == NodeKind::kBreak) {
            if (!s->text.empty() && s->text != break_label) {
                error = "labelled break across await is not supported";
                return s;
            }
            if (!break_target) {
                error = "unlabelled break outside loop/switch";
                return s;
            }
            return ret(call(break_target, {}, line), line);
        }
        if (s->kind == NodeKind::kContinue) {
            if (!s->text.empty() && s->text != continue_label) {
                error = "labelled continue across await is not supported";
                return s;
            }
            if (!continue_target) {
                error = "unlabelled continue outside loop";
                return s;
            }
            return ret(call(continue_target, {}, line), line);
        }
        return s;
    }

    std::vector<Node*> lower_stmt(Node* s, Node* k) {
        const uint32_t line = s->line;
        switch (s->kind) {
            case NodeKind::kBlock:
                return {block(lower_list(s->list, k), line)};
            case NodeKind::kExprStmt:
                return anf(s->a, [this, k, line](Node* v) {
                    std::vector<Node*> out = {expr_stmt(v, line)};
                    auto tail = call_cont(k, line);
                    out.insert(out.end(), tail.begin(), tail.end());
                    return out;
                }, line);
            case NodeKind::kReturn: {
                if (contains_await(s->a)) {
                    return anf(s->a, [this, s, line](Node* v) {
                        Node* r = mk(NodeKind::kReturn, line);
                        r->a = v;
                        return std::vector<Node*>{lower_abrupt(r)};
                    }, line);
                }
                return {lower_abrupt(s)};
            }
            case NodeKind::kBreak:
            case NodeKind::kContinue:
                return {lower_abrupt(s)};
            case NodeKind::kThrow:
                return anf(s->a, [this, line](Node* v) {
                    if (throw_target)
                        return std::vector<Node*>{ret(call(throw_target, {v}, line), line)};
                    return std::vector<Node*>{throw_stmt(v, line)};
                }, line);
            case NodeKind::kVarDecl: {
                // Multiple declarators: lower each initializer sequentially so `let a = await f(), b = await g(a)` works.
                return lower_var_declarators(s, 0, k);
            }
            case NodeKind::kIf:
                return anf(s->a, [this, s, k, line](Node* test) {
                    Node* iff = mk(NodeKind::kIf, line);
                    iff->a = test;
                    iff->b = lower_branch(s->b, k);
                    iff->c = s->c ? lower_branch(s->c, k) : block(call_cont(k, line), line);
                    return std::vector<Node*>{iff};
                }, line);
            case NodeKind::kWhile: {
                const std::string loop = fresh("__while");
                Node* loop_id = id(loop, line);
                Node* saved_break = break_target;
                Node* saved_cont = continue_target;
                break_target = k;
                continue_target = loop_id;
                Node* body_thunk = thunk(lower_branch_list(s->b, loop_id), line);
                break_target = saved_break;
                continue_target = saved_cont;
                auto iter_body = anf(s->a, [this, body_thunk, k, line](Node* test) {
                    Node* iff = mk(NodeKind::kIf, line);
                    iff->a = test;
                    iff->b = block({ret(call(body_thunk, {}, line), line)}, line);
                    iff->c = block(call_cont(k, line), line);
                    return std::vector<Node*>{iff};
                }, line);
                Node* loop_fn = mk(NodeKind::kFunction, line);
                loop_fn->flag2 = true;
                loop_fn->a = block(std::move(iter_body), line);
                return {let_one(loop, loop_fn, line), ret(call(loop_id, {}, line), line)};
            }
            case NodeKind::kFor: {
                if (contains_await(s->a)) {
                    error = "await in for-loop initializer is not supported";
                    return {};
                }
                std::vector<Node*> out;
                const std::string scope = fresh("__for");
                if (s->a) {
                    if (s->a->kind == NodeKind::kVarDecl) out.push_back(s->a);
                    else out.push_back(expr_stmt(s->a, line));
                }
                (void)scope;
                const std::string loop = fresh("__fori");
                Node* loop_id = id(loop, line);
                Node* step_fn = nullptr;
                if (s->c) {
                    if (contains_await(s->c)) {
                        error = "await in for-loop update clause is not supported";
                        return {};
                    }
                    step_fn = thunk({expr_stmt(s->c, line), ret(call(loop_id, {}, line), line)}, line);
                } else {
                    step_fn = thunk({ret(call(loop_id, {}, line), line)}, line);
                }
                Node* saved_break = break_target;
                Node* saved_cont = continue_target;
                break_target = k;
                continue_target = step_fn;
                auto body_stmts = lower_branch_list(s->d, step_fn);
                break_target = saved_break;
                continue_target = saved_cont;
                Node* body_block = block(std::move(body_stmts), line);
                Node* after_block = block(call_cont(k, line), line);
                auto iter_stmts = anf(s->b ? s->b : bool_true(line), [&](Node* test_v) {
                    Node* iff = mk(NodeKind::kIf, line);
                    iff->a = test_v;
                    iff->b = body_block;
                    iff->c = after_block;
                    return std::vector<Node*>{iff};
                }, line);
                Node* loop_fn = mk(NodeKind::kFunction, line);
                loop_fn->flag2 = true;
                loop_fn->a = block(std::move(iter_stmts), line);
                out.push_back(let_one(loop, loop_fn, line));
                out.push_back(ret(call(loop_id, {}, line), line));
                return out;
            }
            case NodeKind::kForInOf:
                return lower_for_in_of(s, k);
            case NodeKind::kDoWhile: {
                // do { body } while (test) -> run body once then delegate to while(test) { body }
                Node* wh = mk(NodeKind::kWhile, line);
                wh->a = s->b;
                wh->b = s->a;
                // Reuse while lowering with `k`, and lower first body run with continuation into `wh`.
                Node* run_rest = thunk({wh}, line);
                // Wrap: lower_stmt(wh) expects a continuation k; combine into one arrow.
                Node* enter_while = thunk(lower_stmt(wh, k), line);
                Node* saved_break = break_target;
                Node* saved_cont = continue_target;
                break_target = k;
                continue_target = enter_while;
                (void)run_rest;
                auto first = lower_branch_list(s->a, enter_while);
                break_target = saved_break;
                continue_target = saved_cont;
                return first;
            }
            case NodeKind::kTry:
                return lower_try(s, k);
            case NodeKind::kSwitch:
                return lower_switch(s, k);
            case NodeKind::kLabeled: {
                if (s->a && (s->a->kind == NodeKind::kWhile || s->a->kind == NodeKind::kFor ||
                             s->a->kind == NodeKind::kForInOf || s->a->kind == NodeKind::kDoWhile)) {
                    const std::string saved_bl = break_label, saved_cl = continue_label;
                    break_label = s->text;
                    continue_label = s->text;
                    auto r = lower_stmt(s->a, k);
                    break_label = saved_bl;
                    continue_label = saved_cl;
                    return r;
                }
                error = "labelled block containing await is not supported";
                return {};
            }
            default:
                error = "unsupported statement containing await";
                return {};
        }
    }

    Node* bool_true(uint32_t line) {
        Node* b = mk(NodeKind::kBool, line);
        b->number = 1.0;
        return b;
    }

    Node* lower_branch(Node* stmt, Node* k) {
        if (!stmt) return block(call_cont(k), k ? k->line : 1);
        return block(lower_branch_list(stmt, k), stmt->line);
    }

    std::vector<Node*> lower_branch_list(Node* stmt, Node* k) {
        if (!stmt) return call_cont(k);
        if (!needs_lowering(stmt)) {
            const bool abrupt = stmt->kind == NodeKind::kReturn || stmt->kind == NodeKind::kBreak ||
                                stmt->kind == NodeKind::kContinue;
            std::vector<Node*> out = {rewrite_sync(stmt)};
            if (abrupt) return out;
            auto tail = call_cont(k, stmt->line);
            out.insert(out.end(), tail.begin(), tail.end());
            return out;
        }
        return lower_stmt(stmt, k);
    }

    std::vector<Node*> lower_var_declarators(Node* decl, size_t idx, Node* k) {
        if (idx == decl->list.size()) return call_cont(k, decl->line);
        Node* pat = decl->list[idx];
        Node* init = decl->list2[idx];
        const uint32_t line = decl->line;
        Node* rest_k = thunk(lower_var_declarators(decl, idx + 1, k), line);
        auto bind_and_continue = [this, decl, pat, rest_k, line](Node* val) {
            std::vector<Node*> out;
            if (decl->text == "var" && pat->kind == NodeKind::kIdentifier) {
                out.push_back(expr_stmt(assign(pat, val, line), line));
            } else {
                Node* one = mk(NodeKind::kVarDecl, line);
                one->text = decl->text == "var" ? "let" : decl->text;
                one->list.push_back(pat);
                one->list2.push_back(val);
                out.push_back(one);
            }
            auto tail = call_cont(rest_k, line);
            out.insert(out.end(), tail.begin(), tail.end());
            return out;
        };
        if (!init) return call_cont(rest_k, line);
        return anf(init, bind_and_continue, line);
    }

    std::vector<Node*> lower_for_in_of(Node* s, Node* k) {
        const uint32_t line = s->line;
        return anf(s->b, [this, s, k, line](Node* rhs) {
            return lower_for_in_of_from(s, rhs, k, line);
        }, line);
    }

    std::vector<Node*> lower_for_in_of_from(Node* s, Node* rhs, Node* k, uint32_t line) {
        const std::string items = fresh("__items");
        const std::string idx_name = fresh("__i");
        const std::string loop = fresh("__forof");
        Node* loop_id = id(loop, line);

        Node* len_bin = mk(NodeKind::kBinary, line);
        len_bin->text = "<";
        len_bin->a = id(idx_name, line);
        Node* len_mem = mk(NodeKind::kMember, line);
        len_mem->a = id(items, line);
        len_mem->text = "length";
        len_bin->b = len_mem;

        // Read current element into `elem`, then bind loop variable pattern in fresh arrow scope.
        Node* idx_post = mk(NodeKind::kUpdate, line);
        idx_post->text = "++";
        idx_post->flag = false;
        idx_post->a = id(idx_name, line);
        Node* elem_mem = mk(NodeKind::kMember, line);
        elem_mem->flag = true;
        elem_mem->a = id(items, line);
        elem_mem->b = idx_post;

        Node* step_thunk = thunk({ret(call(loop_id, {}, line), line)}, line);
        Node* saved_break = break_target;
        Node* saved_cont = continue_target;
        break_target = k;
        continue_target = step_thunk;
        auto body_stmts = lower_branch_list(s->c, step_thunk);
        break_target = saved_break;
        continue_target = saved_cont;

        std::vector<Node*> iter_body;
        // Binding function receives current element as parameter: `(__elem) => { let pat = __elem; body... }`
        // Wrapping body in a 1-arg arrow guarantees fresh `let`/`const` per iteration.
        Node* target = s->a;
        std::vector<Node*> bind_body;
        if (target->kind == NodeKind::kVarDecl) {
            Node* one = mk(NodeKind::kVarDecl, line);
            one->text = target->text == "var" ? "var" : target->text;
            one->list = target->list;
            one->list2 = {id("__elem", line)};
            if (one->text == "var") rewrite_hoisted_var_decl(one, bind_body);
            else bind_body.push_back(one);
        } else {
            bind_body.push_back(expr_stmt(assign(target, id("__elem", line), line), line));
        }
        bind_body.insert(bind_body.end(), body_stmts.begin(), body_stmts.end());
        Node* binder = mk(NodeKind::kFunction, line);
        binder->flag2 = true;
        binder->list = {id("__elem", line)};
        binder->a = block(std::move(bind_body), line);

        Node* iff = mk(NodeKind::kIf, line);
        iff->a = len_bin;
        iff->b = block({ret(call(binder, {elem_mem}, line), line)}, line);
        iff->c = block(call_cont(k, line), line);

        Node* loop_fn = mk(NodeKind::kFunction, line);
        loop_fn->flag2 = true;
        loop_fn->a = block({iff}, line);

        Node* helper = id(s->text == "of" ? "__toyIterValues" : "__toyIterKeys", line);
        return {
            let_one(items, call(helper, {rhs}, line), line, true),
            let_one(idx_name, num(0, line), line),
            let_one(loop, loop_fn, line),
            ret(call(loop_id, {}, line), line),
        };
    }

    Node* num(double v, uint32_t line) {
        Node* n = mk(NodeKind::kNumber, line);
        n->number = v;
        return n;
    }

    std::vector<Node*> lower_try(Node* s, Node* k) {
        const uint32_t line = s->line;
        const bool has_finally = s->d != nullptr;
        if (!has_finally && !s->c) {
            error = "invalid try statement";
            return {};
        }
        Node* saved_throw = throw_target;

        if (!has_finally) {
            // try { T } catch (e) { C }: both async rejections (via throw_target) and sync
            // runtime exceptions (via kTry) funnel into __catch(err).
            const std::string err = fresh("__err");
            const std::string sync_err = fresh("__serr");
            const std::string cf = fresh("__catch");
            std::vector<Node*> cb;
            if (s->b) {
                Node* bind = mk(NodeKind::kVarDecl, line);
                bind->text = "let";
                bind->list = {s->b};
                bind->list2 = {id(err, line)};
                cb.push_back(bind);
            }
            auto rest = lower_list(s->c->list, k);  // throw_target is already saved_throw
            cb.insert(cb.end(), rest.begin(), rest.end());
            Node* catch_fn = mk(NodeKind::kFunction, line);
            catch_fn->flag2 = true;
            catch_fn->list = {id(err, line)};
            catch_fn->a = block(std::move(cb), line);

            throw_target = id(cf, line);
            auto try_body = lower_list(s->a->list, k);
            throw_target = saved_throw;

            Node* try_n = mk(NodeKind::kTry, line);
            try_n->a = block(std::move(try_body), line);
            try_n->b = id(sync_err, line);
            try_n->c = block({ret(call(id(cf, line), {id(sync_err, line)}, line), line)}, line);
            return {let_one(cf, catch_fn, line, true), try_n};
        }

        // try { T } catch (e) { C } finally { F }
        // 0=normal, 1=throw, 2=return, 3=break, 4=continue
        Node* saved_ret = return_target;
        Node* saved_break = break_target;
        Node* saved_cont = continue_target;
        const std::string st = fresh("__fst");
        const std::string sv = fresh("__fsv");
        const std::string err = fresh("__ferr");
        const std::string sync_err = fresh("__fserr");
        const std::string after_f = fresh("__afterF");
        const std::string run_f = fresh("__runF");
        const std::string cf = fresh("__fcatch");

        std::vector<Node*> dispatch;
        auto mk_if_state = [&](int code, std::vector<Node*> body) {
            Node* cond = mk(NodeKind::kBinary, line);
            cond->text = "===";
            cond->a = id(st, line);
            cond->b = num(code, line);
            Node* iff = mk(NodeKind::kIf, line);
            iff->a = cond;
            iff->b = block(std::move(body), line);
            return iff;
        };
        if (saved_throw) {
            dispatch.push_back(mk_if_state(1, {ret(call(saved_throw, {id(sv, line)}, line), line)}));
        } else {
            dispatch.push_back(mk_if_state(1, {throw_stmt(id(sv, line), line)}));
        }
        if (saved_ret) {
            dispatch.push_back(mk_if_state(2, {ret(call(saved_ret, {id(sv, line)}, line), line)}));
        } else {
            dispatch.push_back(mk_if_state(2, {ret(call(id("__resolve__", line), {id(sv, line)}, line), line)}));
        }
        if (saved_break) dispatch.push_back(mk_if_state(3, {ret(call(saved_break, {}, line), line)}));
        if (saved_cont) dispatch.push_back(mk_if_state(4, {ret(call(saved_cont, {}, line), line)}));
        auto normal_tail = call_cont(k, line);
        dispatch.insert(dispatch.end(), normal_tail.begin(), normal_tail.end());
        Node* after_fn = thunk(std::move(dispatch), line);

        // runF: abrupt completions inside F override pending state directly.
        Node* run_f_fn = [&] {
            return_target = saved_ret;
            break_target = saved_break;
            continue_target = saved_cont;
            throw_target = saved_throw;
            return thunk(lower_list(s->d->list, id(after_f, line)), line);
        }();

        auto abrupt_fn = [&](int code) {
            Node* fn = mk(NodeKind::kFunction, line);
            fn->flag2 = true;
            const bool takes_val = code == 1 || code == 2;
            if (takes_val) fn->list = {id("__rv", line)};
            std::vector<Node*> b;
            b.push_back(expr_stmt(assign(id(st, line), num(code, line), line), line));
            if (takes_val) b.push_back(expr_stmt(assign(id(sv, line), id("__rv", line), line), line));
            b.push_back(ret(call(id(run_f, line), {}, line), line));
            fn->a = block(std::move(b), line);
            return fn;
        };

        const std::string rt = fresh("__fret");
        const std::string bt = fresh("__fbrk");
        const std::string ct = fresh("__fcnt");
        const std::string tt = fresh("__fthr");
        const std::string ok_done = fresh("__fok");
        Node* ok_fn = thunk({
            expr_stmt(assign(id(st, line), num(0, line), line), line),
            ret(call(id(run_f, line), {}, line), line),
        }, line);

        // Build __fcatch(err): runs catch block C (or records throw) then finally F.
        return_target = id(rt, line);
        if (saved_break) break_target = id(bt, line);
        if (saved_cont) continue_target = id(ct, line);
        throw_target = id(tt, line);  // throws inside C bypass this catch but still run finally F
        std::vector<Node*> catch_body;
        if (s->c) {
            catch_body.push_back(expr_stmt(assign(id(st, line), num(1, line), line), line));
            if (s->b) {
                Node* bind = mk(NodeKind::kVarDecl, line);
                bind->text = "let";
                bind->list = {s->b};
                bind->list2 = {id(err, line)};
                catch_body.push_back(bind);
            }
            auto c_lowered = lower_list(s->c->list, id(ok_done, line));
            catch_body.insert(catch_body.end(), c_lowered.begin(), c_lowered.end());
        } else {
            catch_body.push_back(expr_stmt(assign(id(st, line), num(1, line), line), line));
            catch_body.push_back(expr_stmt(assign(id(sv, line), id(err, line), line), line));
            catch_body.push_back(ret(call(id(run_f, line), {}, line), line));
        }
        Node* catch_fn = mk(NodeKind::kFunction, line);
        catch_fn->flag2 = true;
        catch_fn->list = {id(err, line)};
        catch_fn->a = block(std::move(catch_body), line);

        // Lower T with abrupt targets routed through F and throws routed to __fcatch.
        return_target = id(rt, line);
        break_target = saved_break ? id(bt, line) : nullptr;
        continue_target = saved_cont ? id(ct, line) : nullptr;
        throw_target = id(cf, line);
        auto try_body = lower_list(s->a->list, id(ok_done, line));

        return_target = saved_ret;
        break_target = saved_break;
        continue_target = saved_cont;
        throw_target = saved_throw;

        Node* try_n = mk(NodeKind::kTry, line);
        try_n->a = block(std::move(try_body), line);
        try_n->b = id(sync_err, line);
        try_n->c = block({ret(call(id(cf, line), {id(sync_err, line)}, line), line)}, line);

        std::vector<Node*> out = {
            let_one(st, num(0, line), line),
            let_one(sv, nullptr, line),
            let_one(after_f, after_fn, line, true),
            let_one(run_f, run_f_fn, line, true),
            let_one(rt, abrupt_fn(2), line, true),
            let_one(tt, abrupt_fn(1), line, true),
        };
        if (saved_break) out.push_back(let_one(bt, abrupt_fn(3), line, true));
        if (saved_cont) out.push_back(let_one(ct, abrupt_fn(4), line, true));
        out.push_back(let_one(ok_done, ok_fn, line, true));
        out.push_back(let_one(cf, catch_fn, line, true));
        out.push_back(try_n);
        out.push_back(ret(nullptr, line));
        return out;
    }

    std::vector<Node*> lower_switch(Node* s, Node* k) {
        const uint32_t line = s->line;
        return anf(s->a, [this, s, k, line](Node* disc_val) {
            return lower_switch_cases(s, disc_val, k, line);
        }, line);
    }

    std::vector<Node*> lower_switch_cases(Node* s, Node* disc_val, Node* k, uint32_t line) {
        const std::string disc = fresh("__sw");
        const std::string done = fresh("__swEnd");
        Node* done_id = id(done, line);
        Node* saved_break = break_target;
        break_target = done_id;

        int default_idx = -1;
        for (size_t i = 0; i < s->list.size(); ++i) {
            if (!s->list[i]->a) default_idx = static_cast<int>(i);
        }
        // Chain from last case backwards: if (__sw === test_i) { stmts[i..end] } else chain[i+1]
        auto tail_from = [&](size_t start) -> Node* {
            std::vector<Node*> seq;
            for (size_t j = start; j < s->list.size(); ++j) {
                const auto& body = s->list[j]->list;
                seq.insert(seq.end(), body.begin(), body.end());
            }
            return thunk(lower_list(seq, done_id), line);
        };

        Node* chain = nullptr;
        if (default_idx >= 0) {
            chain = tail_from(static_cast<size_t>(default_idx));
        } else {
            chain = done_id;
        }
        for (int i = static_cast<int>(s->list.size()) - 1; i >= 0; --i) {
            Node* cs = s->list[static_cast<size_t>(i)];
            if (!cs->a) continue;
            Node* cond = mk(NodeKind::kBinary, line);
            cond->text = "===";
            cond->a = id(disc, line);
            cond->b = cs->a;
            Node* iff = mk(NodeKind::kIf, line);
            iff->a = cond;
            iff->b = block({ret(call(tail_from(static_cast<size_t>(i)), {}, line), line)}, line);
            iff->c = block({ret(call(chain, {}, line), line)}, line);
            chain = thunk({iff}, line);
        }
        break_target = saved_break;
        auto after_switch = thunk(call_cont(k, line), line);
        return {
            let_one(disc, disc_val, line, true),
            let_one(done, after_switch, line, true),
            ret(call(chain, {}, line), line),
        };
    }
};

}  // namespace

bool lower_async_body(AstArena& arena, Node* body_block, std::string& error) {
    if (!body_block || body_block->kind != NodeKind::kBlock) return true;
    if (!contains_await(body_block)) {
        // Even without `await`, return/throw must settle the async promise rather than return raw.
        // Interpreter handles kReturn/kThrow on non-suspended async frames, so keep AST as-is.
        return true;
    }
    Lowerer lw{arena};
    lw.collect_vars(body_block);
    // Hoist function declarations at top of async body before any statements.
    std::vector<Node*> prelude;
    std::unordered_set<std::string> seen;
    for (const auto& name : lw.hoisted_vars) {
        if (name.empty() || !seen.insert(name).second) continue;
        Node* d = arena.make(NodeKind::kVarDecl, body_block->line);
        d->text = "var";
        d->list.push_back(lw.id(name, body_block->line));
        d->list2.push_back(nullptr);
        prelude.push_back(d);
    }
    for (const Node* s : body_block->list) {
        if (s->kind == NodeKind::kFunctionDecl) prelude.push_back(const_cast<Node*>(s));
    }
    auto lowered = lw.lower_list(body_block->list, nullptr);
    if (!lw.error.empty()) {
        error = lw.error;
        return false;
    }
    // Guarantee fallthrough resolves undefined if lowered tail ever completes without k.
    lowered.push_back(lw.expr_stmt(lw.call(lw.id("__resolve__"), {lw.undefined()})));
    prelude.insert(prelude.end(), lowered.begin(), lowered.end());
    body_block->list = std::move(prelude);
    return true;
}

}  // namespace toy::js

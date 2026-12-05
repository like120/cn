#include "toy/js/parser.hpp"

#include <utility>

#include "toy/js/lexer.hpp"

namespace toy::js {

namespace {

class Parser {
public:
    explicit Parser(std::string_view src) : lex_(src), result_{} {
        cur_ = lex_.next(true);
        has_cur_ = true;
    }

    ParseResult run_program() {
        Node* prog = make(NodeKind::kProgram, cur_.line);
        while (cur_.kind != TokenKind::kEof && ok()) {
            Node* s = parse_statement();
            if (!s) break;
            prog->list.push_back(s);
        }
        if (!lex_.ok() && ok()) fail(lex_.error().message, lex_.error().line);
        result_.program = ok() ? prog : nullptr;
        return std::move(result_);
    }

    ParseResult run_expression() {
        Node* prog = make(NodeKind::kProgram, cur_.line);
        Node* ret = make(NodeKind::kReturn, cur_.line);
        ret->a = parse_expr(1);
        if (!at_eof()) fail("unexpected token after expression: '" + cur_.text + "'", cur_.line);
        prog->list.push_back(ret);
        result_.program = ok() ? prog : nullptr;
        return std::move(result_);
    }

private:
    Node* make(NodeKind k, uint32_t line = 0) {
        return result_.arena.make(k, line ? line : cur_.line);
    }

    bool ok() const { return result_.error.empty(); }
    bool at_eof() const { return cur_.kind == TokenKind::kEof; }
    bool at(std::string_view s) const { return cur_.text == s && cur_.kind != TokenKind::kEof; }

    void fail(std::string msg, uint32_t line = 0) {
        if (!ok()) return;
        result_.error = std::move(msg);
        result_.error_line = line ? line : cur_.line;
    }

    void bump(bool next_allows_regex = false) {
        const Token prev = cur_;
        bool allow = next_allows_regex;
        if (!next_allows_regex && has_cur_) allow = is_regex_prefix_token(prev, true);
        cur_ = lex_.next(allow);
        if (!lex_.ok()) fail(lex_.error().message, lex_.error().line);
    }

    bool eat(std::string_view s, bool next_allows_regex = false) {
        if (!at(s)) return false;
        bump(next_allows_regex);
        return true;
    }

    bool expect(std::string_view s, bool next_allows_regex = false) {
        if (!eat(s, next_allows_regex)) {
            fail("expected '" + std::string(s) + "' but found '" +
                 (at_eof() ? "<eof>" : cur_.text) + "'");
            return false;
        }
        return true;
    }

    void semicolon() {
        if (eat(";")) return;
        if (in_for_header_ > 0) {
            fail("expected ';' in for-loop header");
            return;
        }
        if (at("}") || at_eof() || cur_.newline_before) return;  // ASI (ECMAScript §12.9)
        fail("expected ';' before '" + cur_.text + "'");
    }

    static bool is_ident_like(const Token& t) {
        return t.kind == TokenKind::kIdentifier ||
               (t.kind == TokenKind::kKeyword &&
                (t.text == "of" || t.text == "async" || t.text == "await" || t.text == "get" ||
                 t.text == "set" || t.text == "static" || t.text == "let" || t.text == "yield"));
    }

    static bool is_property_name_token(const Token& t) {
        return t.kind == TokenKind::kIdentifier || t.kind == TokenKind::kKeyword ||
               t.kind == TokenKind::kString || t.kind == TokenKind::kNumber;
    }

    std::string binding_identifier(bool allow_await_name = false) {
        if (cur_.kind == TokenKind::kIdentifier ||
            (cur_.kind == TokenKind::kKeyword && cur_.text == "of")) {
            std::string s = cur_.text;
            bump();
            return s;
        }
        if (allow_await_name && cur_.kind == TokenKind::kKeyword &&
            (cur_.text == "async" || cur_.text == "await" || cur_.text == "let" ||
             cur_.text == "yield")) {
            std::string s = cur_.text;
            bump();
            return s;
        }
        fail("expected identifier, found '" + cur_.text + "'");
        return "";
    }

    // -------- Statements --------
    Node* parse_statement() {
        if (!ok()) return nullptr;
        const uint32_t line = cur_.line;
        if (at(";")) {
            bump();
            return make(NodeKind::kEmpty, line);
        }
        if (at("{")) return parse_block();
        if (cur_.kind == TokenKind::kKeyword) {
            if (at("var") || at("let") || at("const")) {
                Node* d = parse_var_decl(true);
                semicolon();
                return d;
            }
            if (at("function")) return parse_function_decl(false);
            if (at("async")) {
                // `async function ...` vs identifier `async`
                Lexer probe = lex_;
                if (cur_.text == "async") {
                    // Peek next token without disturbing state.
                    Parser* self = this;
                    (void)self;
                    Token nxt = probe.next(is_regex_prefix_token(cur_, true));
                    if (!nxt.newline_before && nxt.kind == TokenKind::kKeyword && nxt.text == "function") {
                        return parse_function_decl(true);
                    }
                }
            }
            if (at("if")) return parse_if();
            if (at("while")) return parse_while();
            if (at("do")) return parse_do_while();
            if (at("for")) return parse_for();
            if (at("return")) {
                if (function_depth_ == 0) fail("'return' outside of function", line);
                Node* n = make(NodeKind::kReturn, line);
                bump(true);
                if (!at(";") && !at("}") && !at_eof() && !cur_.newline_before) {
                    n->a = parse_expr(1);
                }
                semicolon();
                return n;
            }
            if (at("throw")) {
                Node* n = make(NodeKind::kThrow, line);
                bump(true);
                if (cur_.newline_before) {
                    fail("line terminator not allowed after 'throw'", line);
                    return n;
                }
                n->a = parse_expr(1);
                semicolon();
                return n;
            }
            if (at("break") || at("continue")) {
                const bool is_break = at("break");
                Node* n = make(is_break ? NodeKind::kBreak : NodeKind::kContinue, line);
                bump();
                if (!cur_.newline_before && cur_.kind == TokenKind::kIdentifier) {
                    n->text = cur_.text;
                    bump();
                }
                semicolon();
                return n;
            }
            if (at("try")) return parse_try();
            if (at("switch")) return parse_switch();
            if (at("class")) {
                fail("class declarations are desugared via prototypes; use function constructors");
                return nullptr;
            }
            if (at("debugger")) {
                bump();
                semicolon();
                return make(NodeKind::kEmpty, line);
            }
        }
        // `let` as contextual keyword: `let x = 1`
        if (cur_.kind == TokenKind::kIdentifier && cur_.text == "let") {
            Lexer probe = lex_;
            Token nxt = probe.next(false);
            if (nxt.kind == TokenKind::kIdentifier || nxt.text == "[" || nxt.text == "{") {
                cur_.kind = TokenKind::kKeyword;
                Node* d = parse_var_decl(true);
                semicolon();
                return d;
            }
        }
        // Labeled statement: `ident: stmt`
        if (cur_.kind == TokenKind::kIdentifier) {
            Lexer probe = lex_;
            if (probe.next(false).text == ":") {
                Node* n = make(NodeKind::kLabeled, line);
                n->text = cur_.text;
                bump();
                bump();
                n->a = parse_statement();
                return n;
            }
        }
        Node* n = make(NodeKind::kExprStmt, line);
        n->a = parse_expr(1);
        semicolon();
        return n;
    }

    Node* parse_block() {
        Node* b = make(NodeKind::kBlock);
        expect("{");
        while (!at("}") && !at_eof() && ok()) {
            if (Node* s = parse_statement()) b->list.push_back(s);
            else break;
        }
        expect("}");
        return b;
    }

    Node* parse_var_decl(bool in_statement) {
        Node* n = make(NodeKind::kVarDecl);
        n->text = cur_.text;
        const bool is_const = n->text == "const";
        bump(true);
        do {
            Node* pat = parse_binding_pattern();
            Node* init = nullptr;
            if (eat("=", true)) {
                init = parse_expr(2);
            } else if (is_const && !(in_for_header_ > 0 && (at("in") || at("of")))) {
                if (in_statement || !(at("in") || at("of"))) fail("missing initializer in const declaration");
            }
            n->list.push_back(pat);
            n->list2.push_back(init);
        } while (eat(",", true) && ok());
        return n;
    }

    Node* parse_function_decl(bool is_async) {
        Node* decl = make(NodeKind::kFunctionDecl);
        if (is_async) bump();
        expect("function");
        if (eat("*")) {
            fail("generator functions (function*) are not supported");
            return decl;
        }
        Node* fn = parse_function_tail(is_async, false);
        if (fn && fn->text.empty()) fail("function declaration requires a name");
        decl->a = fn;
        return decl;
    }

    Node* parse_function_tail(bool is_async, bool is_arrow) {
        Node* fn = make(NodeKind::kFunction);
        fn->flag = is_async;
        fn->flag2 = is_arrow;
        if (!is_arrow && cur_.kind == TokenKind::kIdentifier) {
            fn->text = cur_.text;
            bump();
        }
        expect("(");
        if (!at(")")) {
            do {
                if (eat("...")) {
                    Node* r = make(NodeKind::kRest);
                    r->a = parse_binding_pattern();
                    fn->list.push_back(r);
                    break;
                }
                Node* p = parse_binding_pattern();
                if (eat("=", true)) {
                    Node* ap = make(NodeKind::kAssignPattern);
                    ap->a = p;
                    ap->b = parse_expr(2);
                    p = ap;
                }
                fn->list.push_back(p);
            } while (eat(",") && !at(")") && ok());
        }
        expect(")");
        if (is_arrow) expect("=>", true);
        ++function_depth_;
        const bool saved_async = in_async_;
        in_async_ = is_async;
        if (is_arrow && !at("{")) {
            Node* body = make(NodeKind::kBlock);
            Node* ret = make(NodeKind::kReturn);
            ret->a = parse_expr(2);
            body->list.push_back(ret);
            fn->a = body;
            fn->aux = "expr";
        } else {
            fn->a = parse_block();
        }
        in_async_ = saved_async;
        --function_depth_;
        if (is_async && ok() && fn->a) {
            std::string lerr;
            if (!lower_async_body(result_.arena, fn->a, lerr)) fail(lerr, fn->line);
        }
        return fn;
    }

    Node* parse_if() {
        Node* n = make(NodeKind::kIf);
        bump();
        expect("(");
        n->a = parse_expr(1);
        expect(")", true);  // statement follows ")": /re/ is a regex
        n->b = parse_statement();
        if (eat("else")) {
            n->c = parse_statement();
        }
        return n;
    }

    Node* parse_while() {
        Node* n = make(NodeKind::kWhile);
        bump();
        expect("(");
        n->a = parse_expr(1);
        expect(")", true);
        n->b = parse_statement();
        return n;
    }

    Node* parse_do_while() {
        Node* n = make(NodeKind::kDoWhile);
        bump();
        n->a = parse_statement();
        expect("while");
        expect("(");
        n->b = parse_expr(1);
        expect(")");
        eat(";");
        return n;
    }

    Node* parse_for() {
        const uint32_t line = cur_.line;
        bump();
        expect("(");
        ++in_for_header_;
        const bool saved_allow_in = allow_in_;
        allow_in_ = false;

        Node* init = nullptr;
        if (!at(";")) {
            if (at("var") || at("let") || at("const")) {
                init = parse_var_decl(false);
            } else {
                init = parse_expr(1);
            }
        }
        if (at("in") || at("of")) {
            Node* n = make(NodeKind::kForInOf, line);
            n->text = cur_.text;
            n->a = init;
            bump(true);
            allow_in_ = true;
            n->b = parse_expr(1);
            allow_in_ = saved_allow_in;
            --in_for_header_;
            expect(")");
            n->c = parse_statement();
            return n;
        }
        allow_in_ = saved_allow_in;
        Node* n = make(NodeKind::kFor, line);
        n->a = init;
        expect(";");
        if (!at(";")) n->b = parse_expr(1);
        expect(";");
        if (!at(")")) n->c = parse_expr(1);
        --in_for_header_;
        expect(")", true);
        n->d = parse_statement();
        return n;
    }

    Node* parse_try() {
        Node* n = make(NodeKind::kTry);
        bump();
        n->a = parse_block();
        if (eat("catch")) {
            if (eat("(")) {
                n->b = parse_binding_pattern();
                expect(")");
            }
            n->c = parse_block();
        }
        if (eat("finally")) n->d = parse_block();
        if (!n->c && !n->d) fail("try statement requires catch or finally");
        return n;
    }

    Node* parse_switch() {
        Node* n = make(NodeKind::kSwitch);
        bump();
        expect("(");
        n->a = parse_expr(1);
        expect(")");
        expect("{");
        bool saw_default = false;
        while (!at("}") && !at_eof() && ok()) {
            Node* cs = make(NodeKind::kCase);
            if (eat("case")) {
                cs->a = parse_expr(1);
            } else if (eat("default")) {
                if (saw_default) fail("duplicate default clause in switch");
                saw_default = true;
            } else {
                fail("expected 'case' or 'default'");
                break;
            }
            expect(":");
            while (!at("case") && !at("default") && !at("}") && !at_eof() && ok()) {
                cs->list.push_back(parse_statement());
            }
            n->list.push_back(cs);
        }
        expect("}");
        return n;
    }

    // -------- Patterns --------
    Node* to_pattern(Node* e) {
        if (!e) return e;
        if (e->kind == NodeKind::kIdentifier || e->kind == NodeKind::kMember) return e;
        if (e->kind == NodeKind::kAssign && e->text == "=") {
            e->kind = NodeKind::kAssignPattern;
            return e;
        }
        if (e->kind == NodeKind::kArrayLiteral) {
            e->kind = NodeKind::kArrayPattern;
            for (auto& item : e->list) {
                if (item && item->kind == NodeKind::kSpread) item->kind = NodeKind::kRest;
                item = to_pattern(item);
            }
            return e;
        }
        if (e->kind == NodeKind::kObjectLiteral) {
            e->kind = NodeKind::kObjectPattern;
            for (auto& p : e->props) {
                if (p.spread) {
                    p.value = to_pattern(p.value);
                } else {
                    p.value = to_pattern(p.value);
                }
            }
            return e;
        }
        if (e->kind == NodeKind::kSpread) {
            e->kind = NodeKind::kRest;
            e->a = to_pattern(e->a);
            return e;
        }
        fail("invalid assignment/binding target", e->line);
        return e;
    }

    Node* parse_binding_pattern() {
        if (eat("[")) {
            Node* p = make(NodeKind::kArrayPattern);
            while (!at("]") && !at_eof() && ok()) {
                if (eat(",")) {
                    p->list.push_back(nullptr);
                    continue;
                }
                if (eat("...")) {
                    Node* r = make(NodeKind::kRest);
                    r->a = parse_binding_pattern();
                    p->list.push_back(r);
                } else {
                    Node* el = parse_binding_pattern();
                    if (eat("=", true)) {
                        Node* ap = make(NodeKind::kAssignPattern);
                        ap->a = el;
                        ap->b = parse_expr(2);
                        el = ap;
                    }
                    p->list.push_back(el);
                }
                if (!at("]")) expect(",");
            }
            expect("]");
            return p;
        }
        if (eat("{")) {
            Node* p = make(NodeKind::kObjectPattern);
            while (!at("}") && !at_eof() && ok()) {
                ObjectProp prop;
                if (eat("...")) {
                    prop.spread = true;
                    prop.value = parse_binding_pattern();
                } else {
                    if (eat("[")) {
                        prop.computed = true;
                        prop.key_expr = parse_expr(1);
                        expect("]");
                    } else if (is_property_name_token(cur_)) {
                        prop.key = cur_.text;
                        if (cur_.kind == TokenKind::kString || cur_.kind == TokenKind::kNumber) {
                            prop.key = cur_.kind == TokenKind::kString ? cur_.text : cur_.text;
                        }
                        bump();
                    } else {
                        fail("expected property name in object pattern");
                        break;
                    }
                    if (eat(":")) {
                        prop.value = parse_binding_pattern();
                    } else {
                        Node* id = make(NodeKind::kIdentifier);
                        id->text = prop.key;
                        prop.value = id;
                    }
                    if (eat("=", true)) {
                        Node* ap = make(NodeKind::kAssignPattern);
                        ap->a = prop.value;
                        ap->b = parse_expr(2);
                        prop.value = ap;
                    }
                }
                p->props.push_back(prop);
                if (!at("}")) expect(",");
            }
            expect("}");
            return p;
        }
        Node* id = make(NodeKind::kIdentifier);
        id->text = binding_identifier(true);
        return id;
    }

    // -------- Expressions (Pratt) --------
    static int binary_prec(std::string_view op, bool allow_in) {
        if (op == "??") return 4;
        if (op == "||") return 5;
        if (op == "&&") return 6;
        if (op == "|") return 7;
        if (op == "^") return 8;
        if (op == "&") return 9;
        if (op == "==" || op == "!=" || op == "===" || op == "!==") return 10;
        if (op == "<" || op == ">" || op == "<=" || op == ">=" || op == "instanceof" ||
            (allow_in && op == "in")) return 11;
        if (op == "<<" || op == ">>" || op == ">>>") return 12;
        if (op == "+" || op == "-") return 13;
        if (op == "*" || op == "/" || op == "%") return 14;
        if (op == "**") return 15;
        return 0;
    }

    static bool is_assign_op(std::string_view op) {
        return op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" ||
               op == "**=" || op == "<<=" || op == ">>=" || op == ">>>=" || op == "&=" ||
               op == "|=" || op == "^=" || op == "&&=" || op == "||=" || op == "?" "?=";
    }

    Node* parse_expr(int min_prec) {
        if (!ok()) return nullptr;
        if (min_prec == 1) {
            Node* first = parse_expr(2);
            if (at(",")) {
                Node* seq = make(NodeKind::kSequence, first ? first->line : cur_.line);
                seq->list.push_back(first);
                while (eat(",", true) && ok()) seq->list.push_back(parse_expr(2));
                return seq;
            }
            return first;
        }
        Node* left = parse_unary();
        while (ok() && left) {
            const uint32_t line = cur_.line;
            if (min_prec <= 2 && cur_.kind == TokenKind::kPunctuator && is_assign_op(cur_.text)) {
                const std::string op = cur_.text;
                if (op == "=") left = to_pattern(left);
                else if (left->kind != NodeKind::kIdentifier && left->kind != NodeKind::kMember) {
                    fail("invalid left-hand side in assignment", line);
                }
                bump(true);
                Node* rhs = parse_expr(2);
                Node* as = make(NodeKind::kAssign, line);
                as->text = op;
                as->a = left;
                as->b = rhs;
                left = as;
                continue;
            }
            if (min_prec <= 3 && at("?")) {
                bump(true);
                const bool saved = allow_in_;
                allow_in_ = true;
                Node* cons = parse_expr(2);
                allow_in_ = saved;
                expect(":", true);
                Node* alt = parse_expr(2);
                Node* c = make(NodeKind::kConditional, line);
                c->a = left;
                c->b = cons;
                c->c = alt;
                left = c;
                continue;
            }
            const int prec = binary_prec(cur_.text, allow_in_);
            if (prec == 0 || prec < min_prec) break;
            if (cur_.kind != TokenKind::kPunctuator && cur_.kind != TokenKind::kKeyword) break;
            const std::string op = cur_.text;
            bump(true);
            const bool right_assoc = op == "**";
            Node* right = parse_expr(right_assoc ? prec : prec + 1);
            Node* bin = make(NodeKind::kBinary, line);
            bin->text = op;
            bin->a = left;
            bin->b = right;
            left = bin;
        }
        return left;
    }

    Node* parse_unary() {
        const uint32_t line = cur_.line;
        if (cur_.kind == TokenKind::kPunctuator &&
            (at("!") || at("~") || at("+") || at("-") || at("++") || at("--"))) {
            const std::string op = cur_.text;
            bump(true);
            Node* arg = parse_unary();
            if (op == "++" || op == "--") {
                if (arg && arg->kind != NodeKind::kIdentifier && arg->kind != NodeKind::kMember) {
                    fail("invalid operand for prefix " + op, line);
                }
                Node* u = make(NodeKind::kUpdate, line);
                u->text = op;
                u->flag = true;
                u->a = arg;
                return u;
            }
            Node* u = make(NodeKind::kUnary, line);
            u->text = op;
            u->a = arg;
            return u;
        }
        if (cur_.kind == TokenKind::kKeyword &&
            (at("typeof") || at("void") || at("delete"))) {
            const std::string op = cur_.text;
            bump(true);
            Node* u = make(NodeKind::kUnary, line);
            u->text = op;
            u->a = parse_unary();
            return u;
        }
        if (in_async_ && at("await")) {
            bump(true);
            Node* n = make(NodeKind::kAwait, line);
            n->a = parse_unary();
            return n;
        }
        Node* e = parse_postfix();
        while (ok() && !cur_.newline_before && (at("++") || at("--"))) {
            if (e->kind != NodeKind::kIdentifier && e->kind != NodeKind::kMember) {
                fail("invalid operand for postfix update", line);
                break;
            }
            Node* u = make(NodeKind::kUpdate, line);
            u->text = cur_.text;
            u->flag = false;
            u->a = e;
            bump();
            e = u;
        }
        return e;
    }

    std::vector<Node*> parse_arguments() {
        std::vector<Node*> args;
        expect("(", true);
        while (!at(")") && !at_eof() && ok()) {
            if (eat("...", true)) {
                Node* sp = make(NodeKind::kSpread);
                sp->a = parse_expr(2);
                args.push_back(sp);
            } else {
                args.push_back(parse_expr(2));
            }
            if (!at(")")) expect(",", true);
        }
        expect(")");
        return args;
    }

    Node* parse_postfix() {
        Node* e = parse_primary();
        while (ok() && e) {
            if (at(".") || at("?.")) {
                const bool optional = at("?.");
                bump(true);
                if (optional && at("(")) {
                    Node* call = make(NodeKind::kCall, e->line);
                    call->a = e;
                    call->flag = true;
                    call->list = parse_arguments();
                    e = call;
                    continue;
                }
                if (optional && at("[")) {
                    bump(true);
                    Node* m = make(NodeKind::kMember, e->line);
                    m->a = e;
                    m->flag = true;
                    m->flag2 = true;
                    m->b = parse_expr(1);
                    expect("]");
                    e = m;
                    continue;
                }
                if (!is_property_name_token(cur_)) {
                    fail("expected property name after '.'");
                    break;
                }
                Node* m = make(NodeKind::kMember, e->line);
                m->a = e;
                m->flag = false;
                m->flag2 = optional;
                m->text = cur_.text;
                bump();
                e = m;
            } else if (eat("[", true)) {
                Node* m = make(NodeKind::kMember, e->line);
                m->a = e;
                m->flag = true;
                m->b = parse_expr(1);
                expect("]");
                e = m;
            } else if (at("(")) {
                Node* call = make(NodeKind::kCall, e->line);
                call->a = e;
                call->list = parse_arguments();
                e = call;
            } else {
                break;
            }
        }
        return e;
    }

    // Scans a copy of the lexer to check if `( ... )` at the current position is
    // immediately followed by `=>` (template literal text never emits ')' tokens).
    bool paren_starts_arrow() {
        Lexer probe = lex_;
        int depth = 1;  // cur_ is '('
        bool allow = true;
        int guard = 0;
        while (probe.ok() && guard++ < 100000) {
            Token t = probe.next(allow);
            if (t.kind == TokenKind::kEof) return false;
            if (t.kind == TokenKind::kTemplateHead || t.kind == TokenKind::kTemplateMiddle) {
                allow = true;
                continue;
            }
            if (t.text == "(") ++depth;
            else if (t.text == ")") {
                if (--depth == 0) {
                    Token after = probe.next(true);
                    return after.text == "=>";
                }
            }
            allow = is_regex_prefix_token(t, true);
        }
        return false;
    }

    Node* parse_template() {
        Node* t = make(NodeKind::kTemplate, cur_.line);
        if (cur_.kind == TokenKind::kTemplateNoSub) {
            Node* s = make(NodeKind::kString);
            s->text = cur_.text;
            t->list.push_back(s);
            bump();
            return t;
        }
        while (ok() && (cur_.kind == TokenKind::kTemplateHead ||
                        cur_.kind == TokenKind::kTemplateMiddle)) {
            Node* s = make(NodeKind::kString);
            s->text = cur_.text;
            t->list.push_back(s);
            bump(true);
            t->list.push_back(parse_expr(1));
            if (cur_.text != "}") {
                fail("expected '}' to close template substitution");
                break;
            }
            // Consume '}' and lex the remainder of the template directly from raw source.
            cur_ = lex_.resume_template();
            if (!lex_.ok()) {
                fail(lex_.error().message, lex_.error().line);
                break;
            }
            if (cur_.kind == TokenKind::kTemplateTail) {
                Node* tail = make(NodeKind::kString);
                tail->text = cur_.text;
                t->list.push_back(tail);
                bump();
                return t;
            }
        }
        return t;
    }

    Node* parse_object_literal() {
        Node* o = make(NodeKind::kObjectLiteral);
        bump();  // '{'
        while (!at("}") && !at_eof() && ok()) {
            ObjectProp p;
            if (eat("...", true)) {
                p.spread = true;
                p.value = parse_expr(2);
                o->props.push_back(p);
            } else {
                bool is_async_method = false;
                if (at("async")) {
                    Lexer probe = lex_;
                    Token nxt = probe.next(true);
                    if (!nxt.newline_before && is_property_name_token(nxt) && nxt.text != ":") {
                        bump();
                        is_async_method = true;
                    }
                }
                PropKind kind = PropKind::kInit;
                if ((at("get") || at("set")) && !is_async_method) {
                    Lexer probe = lex_;
                    Token nxt = probe.next(true);
                    if (is_property_name_token(nxt) || nxt.text == "[") {
                        kind = at("get") ? PropKind::kGet : PropKind::kSet;
                        bump();
                    }
                }
                if (eat("[", true)) {
                    p.computed = true;
                    p.key_expr = parse_expr(1);
                    expect("]");
                } else if (is_property_name_token(cur_)) {
                    p.key = cur_.kind == TokenKind::kNumber ? number_key(cur_.number) : cur_.text;
                    bump();
                } else {
                    fail("unexpected token in object literal: '" + cur_.text + "'");
                    break;
                }
                if (eat(":", true)) {
                    p.value = parse_expr(2);
                } else if (at("(")) {
                    p.kind = (kind == PropKind::kInit) ? PropKind::kMethod : kind;
                    p.value = parse_function_tail(is_async_method, false);
                } else if (kind == PropKind::kInit && !p.computed) {
                    if (eat("=", true)) {
                        Node* ap = make(NodeKind::kAssignPattern);
                        ap->a = make(NodeKind::kIdentifier);
                        ap->a->text = p.key;
                        ap->b = parse_expr(2);
                        p.value = ap;
                    } else {
                        p.value = make(NodeKind::kIdentifier);
                        p.value->text = p.key;
                    }
                } else {
                    fail("invalid object literal property");
                    break;
                }
                if (p.value && p.value->kind == NodeKind::kFunction && p.value->text.empty()) {
                    p.value->aux = p.key;
                }
                o->props.push_back(p);
            }
            if (!at("}")) expect(",", true);
        }
        expect("}");
        return o;
    }

    static std::string number_key(double v) {
        if (v == static_cast<double>(static_cast<long long>(v)) && std::abs(v) < 1e15) {
            return std::to_string(static_cast<long long>(v));
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.15g", v);
        return buf;
    }

    Node* parse_primary() {
        const uint32_t line = cur_.line;
        if (cur_.kind == TokenKind::kNumber) {
            Node* n = make(NodeKind::kNumber, line);
            n->number = cur_.number;
            bump();
            return n;
        }
        if (cur_.kind == TokenKind::kString) {
            Node* n = make(NodeKind::kString, line);
            n->text = cur_.text;
            bump();
            return n;
        }
        if (cur_.kind == TokenKind::kRegex) {
            Node* n = make(NodeKind::kRegex, line);
            n->text = cur_.text;
            n->aux = cur_.regex_flags;
            bump();
            return n;
        }
        if (cur_.kind == TokenKind::kTemplateNoSub || cur_.kind == TokenKind::kTemplateHead) {
            return parse_template();
        }
        if (at("{")) return parse_object_literal();
        if (at("[")) {
            Node* a = make(NodeKind::kArrayLiteral, line);
            bump(true);
            while (!at("]") && !at_eof() && ok()) {
                if (eat(",")) {
                    a->list.push_back(nullptr);
                    continue;
                }
                if (eat("...", true)) {
                    Node* sp = make(NodeKind::kSpread);
                    sp->a = parse_expr(2);
                    a->list.push_back(sp);
                } else {
                    a->list.push_back(parse_expr(2));
                }
                if (!at("]")) expect(",", true);
            }
            expect("]");
            return a;
        }
        if (at("(")) {
            if (paren_starts_arrow()) return parse_function_tail(false, true);
            bump(true);
            Node* e = parse_expr(1);
            expect(")");
            if (e && (e->kind == NodeKind::kMember || e->kind == NodeKind::kCall)) {
                e->aux = "()";  // grouping breaks optional-chain short-circuit propagation
            }
            return e;
        }
        if (cur_.kind == TokenKind::kKeyword) {
            if (at("true") || at("false")) {
                Node* n = make(NodeKind::kBool, line);
                n->number = at("true") ? 1.0 : 0.0;
                bump();
                return n;
            }
            if (at("null")) {
                bump();
                return make(NodeKind::kNull, line);
            }
            if (at("this")) {
                bump();
                return make(NodeKind::kThis, line);
            }
            if (at("function")) {
                bump(true);
                eat("*");
                return parse_function_tail(false, false);
            }
            if (at("async")) {
                Lexer probe = lex_;
                Token nxt = probe.next(true);
                if (!nxt.newline_before && nxt.text == "function") {
                    bump();
                    bump(true);
                    return parse_function_tail(true, false);
                }
                if (!nxt.newline_before &&
                    (nxt.kind == TokenKind::kIdentifier || nxt.text == "(")) {
                    // async x => ... / async (x, y) => ...
                    bump(true);
                    if (cur_.kind == TokenKind::kIdentifier) {
                        Lexer probe2 = lex_;
                        if (probe2.next(true).text == "=>") {
                            Node* fn = make(NodeKind::kFunction, line);
                            fn->flag = true;
                            fn->flag2 = true;
                            Node* p = make(NodeKind::kIdentifier, line);
                            p->text = cur_.text;
                            bump();
                            expect("=>", true);
                            fn->list.push_back(p);
                            ++function_depth_;
                            const bool sa = in_async_;
                            in_async_ = true;
                            if (at("{")) fn->a = parse_block();
                            else {
                                Node* b = make(NodeKind::kBlock, line);
                                Node* r = make(NodeKind::kReturn, line);
                                r->a = parse_expr(2);
                                b->list.push_back(r);
                                fn->a = b;
                                fn->aux = "expr";
                            }
                            in_async_ = sa;
                            --function_depth_;
                            std::string lerr;
                            if (ok() && !lower_async_body(result_.arena, fn->a, lerr)) fail(lerr, line);
                            return fn;
                        }
                    } else if (at("(") && paren_starts_arrow()) {
                        return parse_function_tail(true, true);
                    }
                    // Otherwise `async` used as plain identifier call/reference.
                    Node* id = make(NodeKind::kIdentifier, line);
                    id->text = "async";
                    return id;
                }
            }
            if (at("new")) {
                bump(true);
                Node* n = make(NodeKind::kNew, line);
                Node* callee = parse_primary();
                while (at(".") || at("[")) {
                    if (eat(".", true)) {
                        Node* m = make(NodeKind::kMember);
                        m->a = callee;
                        m->text = cur_.text;
                        if (!is_property_name_token(cur_)) fail("expected property name");
                        bump();
                        callee = m;
                    } else {
                        eat("[", true);
                        Node* m = make(NodeKind::kMember);
                        m->a = callee;
                        m->flag = true;
                        m->b = parse_expr(1);
                        expect("]");
                        callee = m;
                    }
                }
                n->a = callee;
                if (at("(")) n->list = parse_arguments();
                return n;
            }
            if (is_ident_like(cur_)) {
                Node* id = make(NodeKind::kIdentifier, line);
                id->text = cur_.text;
                bump();
                if (at("=>")) {
                    Node* fn = make(NodeKind::kFunction, line);
                    fn->flag2 = true;
                    fn->list.push_back(id);
                    bump(true);
                    ++function_depth_;
                    const bool sa = in_async_;
                    in_async_ = false;
                    if (at("{")) fn->a = parse_block();
                    else {
                        Node* b = make(NodeKind::kBlock, line);
                        Node* r = make(NodeKind::kReturn, line);
                        r->a = parse_expr(2);
                        b->list.push_back(r);
                        fn->a = b;
                        fn->aux = "expr";
                    }
                    in_async_ = sa;
                    --function_depth_;
                    return fn;
                }
                return id;
            }
            fail("unexpected keyword '" + cur_.text + "' in expression");
            return make(NodeKind::kUndefined, line);
        }
        if (cur_.kind == TokenKind::kIdentifier) {
            Node* id = make(NodeKind::kIdentifier, line);
            id->text = cur_.text;
            bump();
            if (at("=>")) {
                Node* fn = make(NodeKind::kFunction, line);
                fn->flag2 = true;
                fn->list.push_back(id);
                bump(true);
                ++function_depth_;
                const bool sa = in_async_;
                in_async_ = false;
                if (at("{")) fn->a = parse_block();
                else {
                    Node* b = make(NodeKind::kBlock, line);
                    Node* r = make(NodeKind::kReturn, line);
                    r->a = parse_expr(2);
                    b->list.push_back(r);
                    fn->a = b;
                    fn->aux = "expr";
                }
                in_async_ = sa;
                --function_depth_;
                return fn;
            }
            return id;
        }
        fail("unexpected token '" + (at_eof() ? std::string("<eof>") : cur_.text) + "'");
        return make(NodeKind::kUndefined, line);
    }

    Lexer lex_;
    ParseResult result_;
    Token cur_;
    bool has_cur_ = false;
    bool allow_in_ = true;
    bool in_async_ = false;
    int function_depth_ = 0;
    int in_for_header_ = 0;
};

}  // namespace

ParseResult parse_script(std::string_view source) {
    return Parser(source).run_program();
}

ParseResult parse_expression(std::string_view source) {
    return Parser(source).run_expression();
}

}  // namespace toy::js

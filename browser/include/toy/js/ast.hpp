// Phase 8 — JavaScript AST (arena-allocated, stable pointers for closures & lowering).
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace toy::js {

enum class NodeKind : uint8_t {
    // Literals & primary expressions
    kNumber, kString, kBool, kNull, kUndefined, kIdentifier, kThis,
    kArrayLiteral, kObjectLiteral, kFunction, kTemplate, kRegex,
    // Expressions
    kMember,        // a=object, b=property expr (flag: computed, flag2: optional ?.)
    kCall,          // a=callee, list=args (flag: optional ?.)
    kNew,           // a=callee, list=args
    kUnary,         // text=op (! ~ + - typeof void delete), a=operand
    kUpdate,        // text=op (++ --), a=operand, flag: prefix
    kAwait,         // a=operand (only inside async functions before lowering)
    kBinary,        // text=op, a=left, b=right (includes && || ??)
    kConditional,   // a=test, b=consequent, c=alternate
    kAssign,        // text=op (= += -= ... &&= ||= ??=), a=target, b=value
    kSequence,      // list=items
    kSpread,        // a=argument (...x)
    // Patterns (destructuring / params / catch)
    kArrayPattern,  // list=elements (nullptr for elision)
    kObjectPattern, // props: key + value pattern
    kAssignPattern, // a=target, b=default
    kRest,          // a=argument (...rest)
    // Statements
    kProgram, kBlock, kEmpty, kExprStmt,
    kVarDecl,       // text="var"|"let"|"const", list=patterns, list2=initializers (nullable)
    kFunctionDecl,  // a=kFunction
    kIf,            // a=test, b=consequent, c=alternate
    kWhile,         // a=test, b=body
    kDoWhile,       // a=body, b=test
    kFor,           // a=init, b=test, c=update, d=body
    kForInOf,       // text="in"|"of", a=decl/target, b=right, c=body
    kReturn,        // a=argument (nullable)
    kThrow,         // a=argument
    kBreak,         // text=label (empty if none)
    kContinue,      // text=label
    kTry,           // a=block, b=catch pattern (nullable), c=catch block, d=finally block
    kSwitch,        // a=discriminant, list=kCase nodes (a=test or null for default, list=body)
    kCase,
    kLabeled,       // text=label, a=body
};

enum class PropKind : uint8_t { kInit, kGet, kSet, kMethod };

struct Node;

struct ObjectProp {
    std::string key;
    Node* key_expr = nullptr;  // when computed
    Node* value = nullptr;
    bool computed = false;
    bool spread = false;
    PropKind kind = PropKind::kInit;
};

struct Node {
    NodeKind kind = NodeKind::kEmpty;
    uint32_t line = 1;
    std::string text;
    std::string aux;     // regex flags / function inferred name
    double number = 0.0;
    bool flag = false;   // computed / prefix / async / optional
    bool flag2 = false;  // arrow / expression-body arrow / optional chain
    Node* a = nullptr;
    Node* b = nullptr;
    Node* c = nullptr;
    Node* d = nullptr;
    std::vector<Node*> list;
    std::vector<Node*> list2;
    std::vector<ObjectProp> props;
};

class AstArena {
public:
    template <typename... Args>
    Node* make(NodeKind kind, uint32_t line = 1) {
        auto ptr = std::make_unique<Node>();
        ptr->kind = kind;
        ptr->line = line;
        Node* raw = ptr.get();
        nodes_.push_back(std::move(ptr));
        return raw;
    }
    size_t size() const { return nodes_.size(); }

private:
    std::deque<std::unique_ptr<Node>> nodes_;
};

bool contains_await(const Node* n);

// Lowers an async function's body via A-normalization of `await` operands followed by
// block-level continuation-passing over `__toyAwait(value, continuation)`. The interpreter
// provides `__toyAwait` and async promise settlement (`__resolve__`, `__reject__`).
// Returns false (setting `error`) for unsupported await placements (e.g. inside
// short-circuit expressions or try/catch blocks, which require full frame serialization).
bool lower_async_body(AstArena& arena, Node* body_block, std::string& error);

}  // namespace toy::js

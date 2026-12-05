// Phase 8 — JavaScript parser: recursive-descent statements + Pratt expressions.
#pragma once

#include <string>
#include <string_view>

#include "toy/js/ast.hpp"

namespace toy::js {

struct ParseResult {
    Node* program = nullptr;  // owned by `arena`
    AstArena arena;
    std::string error;
    uint32_t error_line = 1;

    bool ok() const { return program != nullptr && error.empty(); }
};

// Parses a classic script / function-body program.
ParseResult parse_script(std::string_view source);

// Parses a standalone expression (event handler snippets wrap statements via parse_script).
ParseResult parse_expression(std::string_view source);

}  // namespace toy::js

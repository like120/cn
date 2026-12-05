// Phase 8 — JavaScript lexer (ECMAScript lexical grammar subset).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace toy::js {

enum class TokenKind : uint8_t {
    kEof,
    kIdentifier,
    kKeyword,
    kNumber,
    kString,
    kRegex,
    kTemplateNoSub,   // `abc`
    kTemplateHead,    // `abc${
    kTemplateMiddle,  // }abc${
    kTemplateTail,    // }abc`
    kPunctuator,
};

struct Token {
    TokenKind kind = TokenKind::kEof;
    std::string text;         // identifier/keyword text, punctuator spelling, decoded string
    double number = 0.0;      // numeric value for kNumber
    std::string regex_flags;  // flags for kRegex (text holds pattern body)
    uint32_t line = 1;
    uint32_t col = 1;
    bool newline_before = false;  // LineTerminator between previous token and this one (ASI)

    bool is(std::string_view s) const { return text == s; }
    bool is_keyword(std::string_view kw) const { return kind == TokenKind::kKeyword && text == kw; }
};

struct LexError {
    std::string message;
    uint32_t line = 1;
    uint32_t col = 1;
};

class Lexer {
public:
    explicit Lexer(std::string_view source);

    // Scans one token. `regex_allowed` tells the lexer whether '/' starts a regular
    // expression literal (expression-start context) or division/assignment operator.
    Token next(bool regex_allowed);

    // Template literal continuation: called by the parser right after the '}' closing
    // a `${ ... }` substitution to scan TemplateMiddle / TemplateTail.
    Token resume_template();

    const LexError& error() const { return error_; }
    bool ok() const { return error_.message.empty(); }
    uint32_t line() const { return line_; }

private:
    char peek(size_t lookahead = 0) const;
    char advance();
    bool consume_line_terminator();
    void skip_trivia(bool& saw_newline);
    Token scan_number();
    Token scan_identifier();
    Token scan_string(char quote);
    Token scan_template_part(bool head);
    Token scan_regex();
    Token make(TokenKind k, std::string text, uint32_t line, uint32_t col, bool nl);
    Token fail(std::string msg, uint32_t line, uint32_t col);

    std::string_view src_;
    size_t pos_ = 0;
    uint32_t line_ = 1;
    uint32_t col_ = 1;
    int template_brace_depth_ = 0;  // tracks nested { } inside ${ ... }
    LexError error_;
};

bool is_keyword(std::string_view word);
bool is_regex_prefix_token(const Token& prev, bool has_prev);

}  // namespace toy::js

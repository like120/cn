#include "toy/js/lexer.hpp"

#include <cmath>
#include <cstdlib>

#include "toy/util/string.hpp"

namespace toy::js {

namespace {

bool is_id_start(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' || cp == '$' || cp >= 0x80;
}

bool is_id_part(uint32_t cp) {
    return is_id_start(cp) || (cp >= '0' && cp <= '9');
}

bool is_dec(char c) { return c >= '0' && c <= '9'; }

}  // namespace

bool is_keyword(std::string_view w) {
    static constexpr std::string_view kWords[] = {
        "break",    "case",   "catch",    "class",      "const",   "continue", "debugger",
        "default",  "delete", "do",       "else",       "export",  "extends",  "false",
        "finally",  "for",    "function", "if",         "import",  "in",       "instanceof",
        "let",      "new",    "null",     "return",     "super",   "switch",   "this",
        "throw",    "true",   "try",      "typeof",     "var",     "void",     "while",
        "with",     "async",  "await",    "of",         "static",  "get",      "set",
        "yield",
    };
    for (auto kw : kWords) {
        if (w == kw) return true;
    }
    return false;
}

bool is_regex_prefix_token(const Token& prev, bool has_prev) {
    if (!has_prev) return true;
    switch (prev.kind) {
        case TokenKind::kIdentifier:
            // `of` in for-of allows expression after it; literals (true/false/null/this) do not.
            return prev.text == "of";
        case TokenKind::kNumber:
        case TokenKind::kString:
        case TokenKind::kRegex:
        case TokenKind::kTemplateNoSub:
        case TokenKind::kTemplateTail:
            return false;
        case TokenKind::kKeyword:
            return !(prev.text == "this" || prev.text == "true" || prev.text == "false" ||
                     prev.text == "null" || prev.text == "super");
        case TokenKind::kTemplateHead:
        case TokenKind::kTemplateMiddle:
            return true;
        case TokenKind::kPunctuator:
            if (prev.text == ")" || prev.text == "]" || prev.text == "}") {
                // `)` may follow `if (...)` / `while (...)` — parser overrides context when needed.
                return false;
            }
            return !(prev.text == "++" || prev.text == "--");
        case TokenKind::kEof:
            return true;
    }
    return true;
}

Lexer::Lexer(std::string_view source) : src_(source) {
    if (src_.size() >= 3 && static_cast<uint8_t>(src_[0]) == 0xEF &&
        static_cast<uint8_t>(src_[1]) == 0xBB && static_cast<uint8_t>(src_[2]) == 0xBF) {
        pos_ = 3;
    }
    if (src_.size() >= 2 && src_[0] == '#' && src_[1] == '!') {
        while (pos_ < src_.size() && src_[pos_] != '\n' && src_[pos_] != '\r') ++pos_;
    }
}

char Lexer::peek(size_t lookahead) const {
    return pos_ + lookahead < src_.size() ? src_[pos_ + lookahead] : '\0';
}

char Lexer::advance() {
    if (pos_ >= src_.size()) return '\0';
    const char c = src_[pos_++];
    if (c == '\n') {
        ++line_;
        col_ = 1;
    } else {
        ++col_;
    }
    return c;
}

bool Lexer::consume_line_terminator() {
    if (peek() == '\r') {
        advance();
        if (peek() == '\n') advance();
        ++line_;
        col_ = 1;
        return true;
    }
    if (peek() == '\n') {
        advance();
        return true;
    }
    if (pos_ + 2 < src_.size() && static_cast<uint8_t>(peek()) == 0xE2 &&
        static_cast<uint8_t>(peek(1)) == 0x80 &&
        (static_cast<uint8_t>(peek(2)) == 0xA8 || static_cast<uint8_t>(peek(2)) == 0xA9)) {
        // U+2028 LINE SEPARATOR / U+2029 PARAGRAPH SEPARATOR
        pos_ += 3;
        ++line_;
        col_ = 1;
        return true;
    }
    return false;
}

void Lexer::skip_trivia(bool& saw_newline) {
    for (;;) {
        if (consume_line_terminator()) {
            saw_newline = true;
            continue;
        }
        const char c = peek();
        if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
            advance();
            continue;
        }
        if (c == '/' && peek(1) == '/') {
            advance();
            advance();
            while (pos_ < src_.size() && peek() != '\r' && peek() != '\n') advance();
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            const uint32_t sl = line_, sc = col_;
            advance();
            advance();
            bool closed = false;
            while (pos_ < src_.size()) {
                if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    closed = true;
                    break;
                }
                if (consume_line_terminator()) saw_newline = true;
                else advance();
            }
            if (!closed && error_.message.empty()) {
                error_ = LexError{"unterminated block comment", sl, sc};
            }
            continue;
        }
        // HTML-like comments allowed in web scripts (Annex B.1.1).
        if (c == '<' && peek(1) == '!' && peek(2) == '-' && peek(3) == '-') {
            while (pos_ < src_.size() && peek() != '\r' && peek() != '\n') advance();
            continue;
        }
        if (c == '-' && peek(1) == '-' && peek(2) == '>' && (pos_ == 0 || saw_newline || col_ == 1)) {
            while (pos_ < src_.size() && peek() != '\r' && peek() != '\n') advance();
            continue;
        }
        break;
    }
}

Token Lexer::make(TokenKind k, std::string text, uint32_t line, uint32_t col, bool nl) {
    Token t;
    t.kind = k;
    t.text = std::move(text);
    t.line = line;
    t.col = col;
    t.newline_before = nl;
    return t;
}

Token Lexer::fail(std::string msg, uint32_t line, uint32_t col) {
    if (error_.message.empty()) error_ = LexError{msg, line, col};
    return make(TokenKind::kEof, "", line, col, false);
}

Token Lexer::scan_number() {
    const uint32_t sl = line_, sc = col_;
    const size_t start = pos_;
    double value = 0.0;
    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'b' || peek(1) == 'B' ||
                          peek(1) == 'o' || peek(1) == 'O')) {
        const char base_ch = static_cast<char>(peek(1) | 0x20);
        const int base = base_ch == 'x' ? 16 : base_ch == 'b' ? 2 : 8;
        advance();
        advance();
        size_t digits = 0;
        for (;;) {
            if (peek() == '_') { advance(); continue; }
            const int hv = util::hex_value(peek());
            if (hv < 0 || hv >= base) break;
            value = value * base + hv;
            advance();
            ++digits;
        }
        if (digits == 0) return fail("expected digits in numeric literal", sl, sc);
        Token t = make(TokenKind::kNumber, std::string(src_.substr(start, pos_ - start)), sl, sc, false);
        t.number = value;
        return t;
    }
    while (is_dec(peek()) || peek() == '_') advance();
    if (peek() == '.') {
        advance();
        while (is_dec(peek()) || peek() == '_') advance();
    }
    if (peek() == 'e' || peek() == 'E') {
        advance();
        if (peek() == '+' || peek() == '-') advance();
        if (!is_dec(peek())) return fail("missing exponent digits", sl, sc);
        while (is_dec(peek())) advance();
    }
    std::string clean;
    for (size_t i = start; i < pos_; ++i) {
        if (src_[i] != '_') clean.push_back(src_[i]);
    }
    Token t = make(TokenKind::kNumber, clean, sl, sc, false);
    t.number = std::strtod(clean.c_str(), nullptr);
    return t;
}

Token Lexer::scan_identifier() {
    const uint32_t sl = line_, sc = col_;
    std::string name;
    while (pos_ < src_.size()) {
        const unsigned char c = static_cast<unsigned char>(peek());
        if (c == '\\' && peek(1) == 'u') {
            advance();
            advance();
            uint32_t cp = 0;
            if (peek() == '{') {
                advance();
                while (util::hex_value(peek()) >= 0) {
                    cp = cp * 16 + static_cast<uint32_t>(util::hex_value(peek()));
                    advance();
                }
                if (peek() == '}') advance();
            } else {
                for (int i = 0; i < 4; ++i) {
                    const int hv = util::hex_value(peek());
                    if (hv < 0) break;
                    cp = cp * 16 + static_cast<uint32_t>(hv);
                    advance();
                }
            }
            util::append_utf8(name, cp);
            continue;
        }
        if (!is_id_part(c)) break;
        // Preserve multi-byte UTF-8 identifier bytes verbatim.
        name.push_back(advance());
    }
    if (name.empty()) {
        advance();
        return fail("unexpected character in source", sl, sc);
    }
    const bool kw = is_keyword(name);
    return make(kw ? TokenKind::kKeyword : TokenKind::kIdentifier, std::move(name), sl, sc, false);
}

Token Lexer::scan_string(char quote) {
    const uint32_t sl = line_, sc = col_;
    advance();  // opening quote
    std::string out;
    while (pos_ < src_.size()) {
        const char c = peek();
        if (c == quote) {
            advance();
            return make(TokenKind::kString, std::move(out), sl, sc, false);
        }
        if (c == '\n' || c == '\r') return fail("unterminated string literal", sl, sc);
        if (c != '\\') {
            out.push_back(advance());
            continue;
        }
        advance();  // backslash
        const char esc = peek();
        if (esc == '\0') return fail("unterminated escape", sl, sc);
        if (consume_line_terminator()) continue;  // line continuation
        advance();
        switch (esc) {
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'v': out.push_back('\v'); break;
            case '0': out.push_back('\0'); break;
            case 'x': {
                const int h1 = util::hex_value(peek()), h2 = util::hex_value(peek(1));
                if (h1 < 0 || h2 < 0) return fail("invalid \\x escape", sl, sc);
                advance();
                advance();
                out.push_back(static_cast<char>((h1 << 4) | h2));
                break;
            }
            case 'u': {
                uint32_t cp = 0;
                if (peek() == '{') {
                    advance();
                    while (util::hex_value(peek()) >= 0) {
                        cp = cp * 16u + static_cast<uint32_t>(util::hex_value(peek()));
                        advance();
                    }
                    if (peek() != '}') return fail("invalid \\u{...} escape", sl, sc);
                    advance();
                } else {
                    for (int i = 0; i < 4; ++i) {
                        const int hv = util::hex_value(peek());
                        if (hv < 0) return fail("invalid \\u escape", sl, sc);
                        cp = cp * 16u + static_cast<uint32_t>(hv);
                        advance();
                    }
                    // Combine UTF-16 surrogate pairs.
                    if (cp >= 0xD800 && cp <= 0xDBFF && peek() == '\\' && peek(1) == 'u') {
                        size_t save = pos_;
                        uint32_t saved_col = col_;
                        advance();
                        advance();
                        uint32_t lo = 0;
                        bool ok_lo = true;
                        for (int i = 0; i < 4; ++i) {
                            const int hv = util::hex_value(peek());
                            if (hv < 0) { ok_lo = false; break; }
                            lo = lo * 16u + static_cast<uint32_t>(hv);
                            advance();
                        }
                        if (ok_lo && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        } else {
                            pos_ = save;
                            col_ = saved_col;
                        }
                    }
                }
                util::append_utf8(out, cp);
                break;
            }
            default:
                out.push_back(esc);
                break;
        }
    }
    return fail("unterminated string literal", sl, sc);
}

Token Lexer::scan_template_part(bool head) {
    const uint32_t sl = line_, sc = col_;
    if (head) advance();  // consume '`' (for middle/tail, '}' already consumed by parser)
    std::string out;
    while (pos_ < src_.size()) {
        const char c = peek();
        if (c == '`') {
            advance();
            return make(head ? TokenKind::kTemplateNoSub : TokenKind::kTemplateTail, std::move(out),
                        sl, sc, false);
        }
        if (c == '$' && peek(1) == '{') {
            advance();
            advance();
            template_brace_depth_ = 0;
            return make(head ? TokenKind::kTemplateHead : TokenKind::kTemplateMiddle, std::move(out),
                        sl, sc, false);
        }
        if (c == '\r') {
            consume_line_terminator();
            out.push_back('\n');  // template cooked CRLF -> LF
            continue;
        }
        if (c == '\\') {
            advance();
            if (consume_line_terminator()) continue;
            const char esc = advance();
            switch (esc) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'v': out.push_back('\v'); break;
                case '0': out.push_back('\0'); break;
                default: out.push_back(esc); break;
            }
            continue;
        }
        if (c == '\n') {
            advance();
            out.push_back('\n');
            continue;
        }
        out.push_back(advance());
    }
    return fail("unterminated template literal", sl, sc);
}

Token Lexer::resume_template() {
    bool nl = false;
    return [&] {
        Token t = scan_template_part(false);
        t.newline_before = nl;
        return t;
    }();
}

Token Lexer::scan_regex() {
    const uint32_t sl = line_, sc = col_;
    advance();  // '/'
    std::string pattern;
    bool in_class = false;
    while (pos_ < src_.size()) {
        const char c = peek();
        if (c == '\n' || c == '\r') return fail("unterminated regular expression", sl, sc);
        if (c == '\\') {
            pattern.push_back(advance());
            if (pos_ < src_.size()) pattern.push_back(advance());
            continue;
        }
        if (c == '[') in_class = true;
        else if (c == ']') in_class = false;
        else if (c == '/' && !in_class) {
            advance();
            Token t = make(TokenKind::kRegex, std::move(pattern), sl, sc, false);
            while (is_id_part(static_cast<unsigned char>(peek()))) t.regex_flags.push_back(advance());
            return t;
        }
        pattern.push_back(advance());
    }
    return fail("unterminated regular expression", sl, sc);
}

Token Lexer::next(bool regex_allowed) {
    if (!error_.message.empty()) return make(TokenKind::kEof, "", line_, col_, false);
    bool nl = false;
    skip_trivia(nl);
    if (!error_.message.empty()) return make(TokenKind::kEof, "", line_, col_, false);
    if (pos_ >= src_.size()) return make(TokenKind::kEof, "", line_, col_, nl);

    const uint32_t sl = line_, sc = col_;
    const unsigned char uc = static_cast<unsigned char>(peek());

    if (peek() == '`') {
        Token t = scan_template_part(true);
        t.newline_before = nl;
        return t;
    }
    if (peek() == '"' || peek() == '\'') {
        Token t = scan_string(peek());
        t.newline_before = nl;
        return t;
    }
    if (is_dec(peek()) || (peek() == '.' && is_dec(peek(1)))) {
        Token t = scan_number();
        t.newline_before = nl;
        return t;
    }
    if (is_id_start(uc)) {
        Token t = scan_identifier();
        t.newline_before = nl;
        return t;
    }
    if (peek() == '/' && regex_allowed) {
        Token t = scan_regex();
        t.newline_before = nl;
        return t;
    }

    // Longest-match punctuator table (ECMAScript §12.7).
    static constexpr std::string_view kPunct4[] = {">>>="};
    static constexpr std::string_view kPunct3[] = {"===", "!==", "**=", "<<=", ">>=", ">>>",
                                                   "&&=", "||=", "?" "?=", "..."};
    static constexpr std::string_view kPunct2[] = {"=>", "==", "!=", "<=", ">=", "&&", "||", "?" "?",
                                                   "?.", "++", "--", "+=", "-=", "*=", "/=", "%=",
                                                   "**", "<<", ">>", "&=", "|=", "^="};
    for (auto p : kPunct4) {
        if (src_.substr(pos_, 4) == p) {
            for (int i = 0; i < 4; ++i) advance();
            return make(TokenKind::kPunctuator, std::string(p), sl, sc, nl);
        }
    }
    for (auto p : kPunct3) {
        if (src_.substr(pos_, 3) == p) {
            for (int i = 0; i < 3; ++i) advance();
            return make(TokenKind::kPunctuator, std::string(p), sl, sc, nl);
        }
    }
    for (auto p : kPunct2) {
        if (src_.substr(pos_, 2) == p) {
            // `?.` followed by a digit is conditional `? .5` (ECMAScript lookahead rule).
            if (p == "?." && is_dec(peek(2))) break;
            advance();
            advance();
            return make(TokenKind::kPunctuator, std::string(p), sl, sc, nl);
        }
    }
    static constexpr std::string_view kSingles = "{}()[];,.?:~+-*/%<>=!&|^";
    const char c = peek();
    if (kSingles.find(c) != std::string_view::npos) {
        if (c == '{') ++template_brace_depth_;
        else if (c == '}' && template_brace_depth_ > 0) --template_brace_depth_;
        advance();
        return make(TokenKind::kPunctuator, std::string(1, c), sl, sc, nl);
    }
    return fail(std::string("unexpected character '") + c + "'", sl, sc);
}

}  // namespace toy::js

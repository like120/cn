// Phase 3 — Hand-written CSS Syntax Level 3 Tokenizer (W3C css-syntax-3 §3–§4).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace toy::css {

enum class CssTokenKind {
    kIdent,
    kFunction,    // ident followed by '('  (value = name without '(')
    kAtKeyword,   // @ident                 (value = name without '@')
    kHash,        // #name                  (value = name without '#', hash_is_id set if valid ident)
    kString,      // "..." or '...'         (value = decoded contents)
    kBadString,   // unescaped newline inside string
    kUrl,         // url(...)               (value = decoded URL)
    kBadUrl,
    kDelim,       // single code point      (value = 1-byte ASCII or UTF-8 seq)
    kNumber,      // number = numeric value
    kPercentage,  // number = numeric value before '%'
    kDimension,   // number = numeric value, value = lowercased unit
    kWhitespace,
    kCdo,         // <!--
    kCdc,         // -->
    kColon,
    kSemicolon,
    kComma,
    kLeftParen,
    kRightParen,
    kLeftBracket,
    kRightBracket,
    kLeftBrace,
    kRightBrace,
    kEof,
};

enum class NumberType { kInteger, kNumber };

struct CssToken {
    CssTokenKind kind = CssTokenKind::kEof;
    std::string value;
    double number = 0.0;
    NumberType number_type = NumberType::kInteger;
    bool hash_is_id = false;

    CssToken() = default;
    explicit CssToken(CssTokenKind k) : kind(k) {}
};

class CssTokenizer {
public:
    explicit CssTokenizer(std::string_view input);

    CssToken next();
    CssToken peek();
    size_t offset() const { return pos_; }

private:
    bool eof(size_t at) const { return at >= input_.size(); }
    char at(size_t i) const { return i < input_.size() ? input_[i] : '\0'; }

    static bool is_ident_start(char c);
    static bool is_ident_char(char c);
    bool valid_escape(size_t i) const;
    bool would_start_ident(size_t i) const;
    bool would_start_number(size_t i) const;

    std::string consume_escape(size_t& i);
    std::string consume_ident_like_name(size_t& i);
    double consume_number(size_t& i, NumberType& type);
    CssToken consume_ident_like();
    CssToken consume_string(char quote);
    CssToken consume_url();
    void consume_remnants_of_bad_url();

    std::string input_;  // preprocessed: CRLF/CR/FF -> LF, NUL -> U+FFFD
    size_t pos_ = 0;
    bool has_peek_ = false;
    CssToken peeked_{};
};

}  // namespace toy::css

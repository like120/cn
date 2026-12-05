#include "toy/css/tokenizer.hpp"

#include <charconv>
#include <cmath>

#include "toy/util/string.hpp"

namespace toy::css {

CssTokenizer::CssTokenizer(std::string_view raw) {
    // css-syntax-3 §3.3 input preprocessing.
    input_.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            input_.push_back('\n');
        } else if (c == '\f') {
            input_.push_back('\n');
        } else if (c == '\0') {
            input_ += "\xEF\xBF\xBD";
        } else {
            input_.push_back(c);
        }
    }
}

bool CssTokenizer::is_ident_start(char c) {
    return util::is_ascii_alpha(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}

bool CssTokenizer::is_ident_char(char c) {
    return is_ident_start(c) || util::is_ascii_digit(c) || c == '-';
}

bool CssTokenizer::valid_escape(size_t i) const {
    return at(i) == '\\' && !eof(i + 1) && at(i + 1) != '\n';
}

bool CssTokenizer::would_start_ident(size_t i) const {
    const char c = at(i);
    if (c == '-') {
        return is_ident_start(at(i + 1)) || at(i + 1) == '-' || valid_escape(i + 1);
    }
    if (is_ident_start(c)) return true;
    if (c == '\\') return valid_escape(i);
    return false;
}

bool CssTokenizer::would_start_number(size_t i) const {
    const char c = at(i);
    if (c == '+' || c == '-') {
        if (util::is_ascii_digit(at(i + 1))) return true;
        return at(i + 1) == '.' && util::is_ascii_digit(at(i + 2));
    }
    if (c == '.') return util::is_ascii_digit(at(i + 1));
    return util::is_ascii_digit(c);
}

std::string CssTokenizer::consume_escape(size_t& i) {
    // at(i) == '\\'
    ++i;
    if (eof(i)) return "\xEF\xBF\xBD";
    if (util::is_ascii_hex(at(i))) {
        uint32_t cp = 0;
        int count = 0;
        while (count < 6 && util::is_ascii_hex(at(i))) {
            cp = cp * 16u + static_cast<uint32_t>(util::hex_value(at(i)));
            ++i;
            ++count;
        }
        // Consume a single optional ASCII whitespace terminator (CRLF already LF).
        if (util::is_ascii_whitespace(at(i))) ++i;
        std::string out;
        util::append_utf8(out, cp);
        return out;
    }
    return std::string(1, input_[i++]);
}

std::string CssTokenizer::consume_ident_like_name(size_t& i) {
    std::string out;
    for (;;) {
        if (is_ident_char(at(i))) {
            out.push_back(input_[i++]);
        } else if (valid_escape(i)) {
            out += consume_escape(i);
        } else {
            break;
        }
    }
    return out;
}

double CssTokenizer::consume_number(size_t& i, NumberType& type) {
    type = NumberType::kInteger;
    const size_t start = i;
    if (at(i) == '+' || at(i) == '-') ++i;
    while (util::is_ascii_digit(at(i))) ++i;
    if (at(i) == '.' && util::is_ascii_digit(at(i + 1))) {
        type = NumberType::kNumber;
        i += 2;
        while (util::is_ascii_digit(at(i))) ++i;
    }
    if (at(i) == 'e' || at(i) == 'E') {
        size_t j = i + 1;
        if (at(j) == '+' || at(j) == '-') ++j;
        if (util::is_ascii_digit(at(j))) {
            type = NumberType::kNumber;
            i = j + 1;
            while (util::is_ascii_digit(at(i))) ++i;
        }
    }
    std::string_view repr(input_.data() + start, i - start);
    if (!repr.empty() && repr.front() == '+') repr.remove_prefix(1);  // from_chars rejects '+'
    double value = 0.0;
    const auto [ptr, ec] = std::from_chars(repr.data(), repr.data() + repr.size(), value);
    if (ec != std::errc{} || ptr != repr.data() + repr.size() || !std::isfinite(value)) {
        return 0.0;
    }
    return value;
}

CssToken CssTokenizer::consume_string(char quote) {
    CssToken tok;
    tok.kind = CssTokenKind::kString;
    ++pos_;  // opening quote
    for (;;) {
        if (eof(pos_)) return tok;  // EOF closes string without error per §4.3.4
        const char c = input_[pos_++];
        if (c == quote) return tok;
        if (c == '\n') {
            --pos_;  // reconsume newline after bad-string
            tok.kind = CssTokenKind::kBadString;
            return tok;
        }
        if (c == '\\') {
            if (eof(pos_)) break;
            if (at(pos_) == '\n') {
                ++pos_;  // escaped newline is a line continuation (removed)
            } else {
                --pos_;  // consume_escape expects pos_ at the '\\' itself
                tok.value += consume_escape(pos_);
            }
        } else {
            tok.value.push_back(c);
        }
    }
    return tok;
}

void CssTokenizer::consume_remnants_of_bad_url() {
    for (;;) {
        if (eof(pos_)) return;
        if (input_[pos_] == ')') {
            ++pos_;
            return;
        }
        if (valid_escape(pos_)) {
            (void)consume_escape(pos_);
        } else {
            ++pos_;
        }
    }
}

CssToken CssTokenizer::consume_url() {
    // Called right after "url(".
    CssToken tok;
    tok.kind = CssTokenKind::kUrl;
    while (util::is_ascii_whitespace(at(pos_))) ++pos_;
    for (;;) {
        if (eof(pos_)) return tok;
        const char c = input_[pos_++];
        if (c == ')') return tok;
        if (util::is_ascii_whitespace(c)) {
            while (util::is_ascii_whitespace(at(pos_))) ++pos_;
            if (at(pos_) == ')' || eof(pos_)) {
                if (!eof(pos_)) ++pos_;
                return tok;
            }
            consume_remnants_of_bad_url();
            tok.kind = CssTokenKind::kBadUrl;
            tok.value.clear();
            return tok;
        }
        if (c == '"' || c == '\'' || c == '(') {
            consume_remnants_of_bad_url();
            tok.kind = CssTokenKind::kBadUrl;
            tok.value.clear();
            return tok;
        }
        if (c == '\\') {
            if (valid_escape(pos_ - 1)) {
                --pos_;
                tok.value += consume_escape(pos_);
            } else {
                consume_remnants_of_bad_url();
                tok.kind = CssTokenKind::kBadUrl;
                tok.value.clear();
                return tok;
            }
        } else {
            tok.value.push_back(c);
        }
    }
}

CssToken CssTokenizer::consume_ident_like() {
    std::string name = consume_ident_like_name(pos_);
    if (at(pos_) != '(') {
        CssToken tok;
        tok.kind = CssTokenKind::kIdent;
        tok.value = std::move(name);
        return tok;
    }
    ++pos_;  // '('
    if (util::ascii_iequals(name, "url")) {
        // §4.3.6: quoted url("...") tokenizes as Function + String + RightParen.
        size_t look = pos_;
        while (util::is_ascii_whitespace(at(look))) ++look;
        if (at(look) != '"' && at(look) != '\'') {
            return consume_url();
        }
    }
    CssToken tok;
    tok.kind = CssTokenKind::kFunction;
    tok.value = util::to_ascii_lower(name);
    return tok;
}

CssToken CssTokenizer::peek() {
    if (!has_peek_) {
        peeked_ = next();
        has_peek_ = true;
    }
    return peeked_;
}

CssToken CssTokenizer::next() {
    if (has_peek_) {
        has_peek_ = false;
        return std::move(peeked_);
    }

    for (;;) {
        if (eof(pos_)) return CssToken{};

        // Comments are consumed before tokenization (§4.3.2), unclosed -> EOF.
        if (at(pos_) == '/' && at(pos_ + 1) == '*') {
            pos_ += 2;
            while (!eof(pos_) && !(at(pos_) == '*' && at(pos_ + 1) == '/')) ++pos_;
            if (!eof(pos_)) pos_ += 2;
            continue;
        }
        break;
    }

    const char c = input_[pos_];
    if (util::is_ascii_whitespace(c)) {
        while (util::is_ascii_whitespace(at(pos_))) ++pos_;
        CssToken tok;
        tok.kind = CssTokenKind::kWhitespace;
        tok.value = " ";
        return tok;
    }
    if (c == '"' || c == '\'') return consume_string(c);

    if (c == '#') {
        ++pos_;
        CssToken tok;
        tok.kind = CssTokenKind::kHash;
        if (is_ident_char(at(pos_)) || valid_escape(pos_)) {
            tok.hash_is_id = would_start_ident(pos_);
            tok.value = consume_ident_like_name(pos_);
        } else {
            tok.kind = CssTokenKind::kDelim;
            tok.value = "#";
        }
        return tok;
    }
    if (c == '(') { ++pos_; return CssToken{CssTokenKind::kLeftParen}; }
    if (c == ')') { ++pos_; return CssToken{CssTokenKind::kRightParen}; }
    if (c == '[') { ++pos_; return CssToken{CssTokenKind::kLeftBracket}; }
    if (c == ']') { ++pos_; return CssToken{CssTokenKind::kRightBracket}; }
    if (c == '{') { ++pos_; return CssToken{CssTokenKind::kLeftBrace}; }
    if (c == '}') { ++pos_; return CssToken{CssTokenKind::kRightBrace}; }
    if (c == ',') { ++pos_; return CssToken{CssTokenKind::kComma}; }
    if (c == ':') { ++pos_; return CssToken{CssTokenKind::kColon}; }
    if (c == ';') { ++pos_; return CssToken{CssTokenKind::kSemicolon}; }

    if (c == '@') {
        if (would_start_ident(pos_ + 1)) {
            ++pos_;
            CssToken tok;
            tok.kind = CssTokenKind::kAtKeyword;
            tok.value = util::to_ascii_lower(consume_ident_like_name(pos_));
            return tok;
        }
    }
    if (c == '<' && at(pos_ + 1) == '!' && at(pos_ + 2) == '-' && at(pos_ + 3) == '-') {
        pos_ += 4;
        return CssToken{CssTokenKind::kCdo};
    }
    if (c == '-' && at(pos_ + 1) == '-' && at(pos_ + 2) == '>') {
        pos_ += 3;
        return CssToken{CssTokenKind::kCdc};
    }
    if (would_start_number(pos_)) {
        CssToken tok;
        const double num = consume_number(pos_, tok.number_type);
        tok.number = num;
        if (would_start_ident(pos_)) {
            tok.kind = CssTokenKind::kDimension;
            tok.value = util::to_ascii_lower(consume_ident_like_name(pos_));
        } else if (at(pos_) == '%') {
            ++pos_;
            tok.kind = CssTokenKind::kPercentage;
        } else {
            tok.kind = CssTokenKind::kNumber;
        }
        return tok;
    }
    if (would_start_ident(pos_)) return consume_ident_like();

    ++pos_;
    CssToken tok(CssTokenKind::kDelim);
    // A backslash that did not start a valid escape (before newline/EOF) is a
    // literal '\' delim token per css-syntax-3 §4.3.8.
    tok.value.assign(1, c);
    return tok;
}

}  // namespace toy::css

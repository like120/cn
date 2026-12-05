#include "toy/html/tokenizer.hpp"

#include "toy/html/entities.hpp"
#include "toy/util/string.hpp"

namespace toy::html {

Tokenizer::Tokenizer(std::string_view input) : input_(input) {
    // Ignore a leading UTF-8 BOM if present (WHATWG encoding sniffing).
    if (input_.size() >= 3 && input_.substr(0, 3) == "\xEF\xBB\xBF") {
        pos_ = 3;
    }
}

void Tokenizer::set_content_model(ContentModel model, std::string_view tag_name) {
    content_model_ = model;
    raw_end_tag_ = util::to_ascii_lower(tag_name);
    state_ = State::kData;
}

char Tokenizer::peek(size_t lookahead) const {
    return pos_ + lookahead < input_.size() ? input_[pos_ + lookahead] : '\0';
}

char Tokenizer::consume() {
    return eof() ? '\0' : input_[pos_++];
}

bool Tokenizer::consume_if(std::string_view literal, bool case_insensitive) {
    if (pos_ + literal.size() > input_.size()) return false;
    const std::string_view slice = input_.substr(pos_, literal.size());
    const bool match = case_insensitive ? util::ascii_iequals(slice, literal) : slice == literal;
    if (match) pos_ += literal.size();
    return match;
}

void Tokenizer::start_tag(bool is_end) {
    current_ = Token{};
    current_.type = is_end ? TokenType::kEndTag : TokenType::kStartTag;
    attr_open_ = false;
}

void Tokenizer::begin_attribute() {
    flush_pending_attribute();
    current_.attributes.push_back(dom::Attribute{});
    attr_open_ = true;
}

void Tokenizer::flush_pending_attribute() {
    if (!attr_open_) return;
    attr_open_ = false;
    auto& attrs = current_.attributes;
    if (attrs.empty()) return;
    if (attrs.back().name.empty()) {
        attrs.pop_back();
        return;
    }
    // HTML5 §13.2.5.33: drop duplicate attributes (first occurrence wins).
    const std::string_view new_name = attrs.back().name;
    for (size_t i = 0; i + 1 < attrs.size(); ++i) {
        if (attrs[i].name == new_name) {
            attrs.pop_back();
            current_.duplicate_attr_dropped = true;
            ++parse_errors_;
            return;
        }
    }
}

void Tokenizer::append_to_current_attr_value(char c) {
    if (!attr_open_) return;
    if (c == '\0') {
        current_.attributes.back().value += "\xEF\xBF\xBD";
    } else {
        current_.attributes.back().value.push_back(c);
    }
}

void Tokenizer::append_char_ref(std::string& sink, bool in_attribute) {
    // Current char '&' has already been consumed.
    size_t eaten = 0;
    std::string decoded = consume_character_reference(input_.substr(pos_), in_attribute, eaten);
    if (eaten == 0) {
        sink.push_back('&');
        return;
    }
    pos_ += eaten;
    sink += decoded;
}

Token Tokenizer::scan_text_content() {
    Token out;
    out.type = TokenType::kCharacter;
    const bool decode_refs = (content_model_ == ContentModel::kRcData);

    while (!eof()) {
        // Appropriate end tag: "</" + tag_name + (whitespace | '/' | '>' | EOF).
        if (input_[pos_] == '<' && pos_ + 2 + raw_end_tag_.size() <= input_.size() &&
            input_[pos_ + 1] == '/') {
            const size_t name_start = pos_ + 2;
            const std::string_view candidate = input_.substr(name_start, raw_end_tag_.size());
            if (util::ascii_iequals(candidate, raw_end_tag_)) {
                const size_t after = name_start + raw_end_tag_.size();
                const char terminator = after < input_.size() ? input_[after] : '\0';
                if (after == input_.size() || util::is_ascii_whitespace(terminator) ||
                    terminator == '/' || terminator == '>') {
                    if (!out.data.empty()) return out;  // emit buffered text first
                    pos_ = name_start;  // resume inside TagName right after "</"
                    content_model_ = ContentModel::kNormal;
                    start_tag(/*is_end=*/true);
                    state_ = State::kTagName;
                    return next_token();
                }
            }
        }
        if (decode_refs && input_[pos_] == '&') {
            ++pos_;
            append_char_ref(out.data, /*in_attribute=*/false);
            continue;
        }
        const char c = input_[pos_++];
        if (c == '\0') {
            ++parse_errors_;
            out.data += "\xEF\xBF\xBD";
        } else if (c == '\r') {
            // HTML5 §13.2.3.5: normalize CRLF and lone CR to LF.
            if (!eof() && input_[pos_] == '\n') ++pos_;
            out.data.push_back('\n');
        } else {
            out.data.push_back(c);
        }
    }

    content_model_ = ContentModel::kNormal;
    if (!out.data.empty()) return out;  // EOF remains at end -> next call returns kEof
    emitted_eof_ = true;
    out.type = TokenType::kEof;
    return out;
}

Token Tokenizer::next_token() {
    if (emitted_eof_) {
        Token t;
        t.type = TokenType::kEof;
        return t;
    }
    if (content_model_ != ContentModel::kNormal && state_ == State::kData) {
        return scan_text_content();
    }

    Token text_run;
    text_run.type = TokenType::kCharacter;

    auto emit_tag = [&]() -> Token {
        flush_pending_attribute();
        Token out = std::move(current_);
        current_ = Token{};
        state_ = State::kData;
        return out;
    };
    auto emit_comment = [&]() -> Token {
        Token out = std::move(current_);
        current_ = Token{};
        state_ = State::kData;
        return out;
    };
    auto emit_doctype = [&]() -> Token {
        if (current_.name != "html") current_.force_quirks = true;
        Token out = std::move(current_);
        current_ = Token{};
        state_ = State::kData;
        return out;
    };

    auto emit_eof = [&]() -> Token {
        emitted_eof_ = true;
        Token t;
        t.type = TokenType::kEof;
        return t;
    };

    for (;;) {
        // Handle EOF explicitly BEFORE consume() so end-of-input is never
        // confused with a literal U+0000 byte in the input stream.
        const bool at_eof = eof();
        if (at_eof) {
            switch (state_) {
                case State::kData: {
                    if (!text_run.data.empty()) return text_run;
                    return emit_eof();
                }
                case State::kTagOpen:
                    ++parse_errors_;
                    text_run.data.push_back('<');
                    state_ = State::kData;
                    continue;
                case State::kEndTagOpen:
                    ++parse_errors_;
                    text_run.data += "</";
                    state_ = State::kData;
                    continue;
                case State::kBogusComment:
                case State::kCommentStart:
                case State::kComment:
                    return emit_comment();
                case State::kCommentStartDash:
                    return emit_comment();
                case State::kCommentEndDash:
                    current_.data.push_back('-');
                    return emit_comment();
                case State::kCommentEnd:
                    current_.data += "--";
                    return emit_comment();
                case State::kCommentEndBang:
                    current_.data += "--!";
                    return emit_comment();
                case State::kDoctype:
                case State::kBeforeDoctypeName:
                    current_.force_quirks = true;
                    return emit_doctype();
                case State::kDoctypeName:
                case State::kAfterDoctypeName:
                    return emit_doctype();
                default:
                    // EOF inside any tag/attribute state drops the partial tag.
                    ++parse_errors_;
                    current_ = Token{};
                    attr_open_ = false;
                    state_ = State::kData;
                    continue;
            }
        }

        const char c = consume();
        switch (state_) {
            case State::kData: {
                if (c == '<') {
                    if (!text_run.data.empty()) {
                        --pos_;  // reprocess '<' on next call
                        return text_run;
                    }
                    state_ = State::kTagOpen;
                } else if (c == '&') {
                    size_t eaten = 0;
                    std::string decoded =
                        consume_character_reference(input_.substr(pos_), false, eaten);
                    if (eaten > 0) {
                        pos_ += eaten;
                        text_run.data += decoded;
                    } else {
                        text_run.data.push_back('&');
                    }
                } else if (c == '\0') {
                    ++parse_errors_;
                    text_run.data += "\xEF\xBF\xBD";
                } else if (c == '\r') {
                    if (peek() == '\n') ++pos_;
                    text_run.data.push_back('\n');
                } else {
                    text_run.data.push_back(c);
                }
                break;
            }
            case State::kTagOpen: {
                if (c == '!') {
                    state_ = State::kMarkupDeclarationOpen;
                } else if (c == '/') {
                    state_ = State::kEndTagOpen;
                } else if (util::is_ascii_alpha(c)) {
                    start_tag(false);
                    reconsume(State::kTagName);
                } else {
                    if (c != '<') ++parse_errors_;
                    if (c == '?') {
                        current_ = Token{};
                        current_.type = TokenType::kComment;
                        reconsume(State::kBogusComment);
                    } else {
                        text_run.data.push_back('<');
                        reconsume(State::kData);
                    }
                }
                break;
            }
            case State::kEndTagOpen: {
                if (util::is_ascii_alpha(c)) {
                    start_tag(true);
                    reconsume(State::kTagName);
                } else if (c == '>') {
                    ++parse_errors_;  // "</>" ignored per spec
                    state_ = State::kData;
                } else if (at_eof) {
                    ++parse_errors_;
                    text_run.data += "</";
                    reconsume(State::kData);
                } else {
                    ++parse_errors_;
                    current_ = Token{};
                    current_.type = TokenType::kComment;
                    reconsume(State::kBogusComment);
                }
                break;
            }
            case State::kTagName: {
                if (util::is_ascii_whitespace(c)) {
                    state_ = State::kBeforeAttributeName;
                } else if (c == '/') {
                    state_ = State::kSelfClosingStartTag;
                } else if (c == '>') {
                    return emit_tag();
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;  // incomplete tag at EOF is dropped
                } else if (c == '\0') {
                    ++parse_errors_;
                    current_.name += "\xEF\xBF\xBD";
                } else {
                    current_.name.push_back(util::ascii_lower(c));
                }
                break;
            }
            case State::kBeforeAttributeName: {
                if (util::is_ascii_whitespace(c)) {
                    break;
                } else if (c == '/' || c == '>' || at_eof) {
                    reconsume(State::kAfterAttributeName);
                } else {
                    if (c == '=') ++parse_errors_;
                    begin_attribute();
                    reconsume(State::kAttributeName);
                }
                break;
            }
            case State::kAttributeName: {
                if (util::is_ascii_whitespace(c) || c == '/' || c == '>' || at_eof) {
                    reconsume(State::kAfterAttributeName);
                } else if (c == '=') {
                    state_ = State::kBeforeAttributeValue;
                } else if (c == '\0') {
                    ++parse_errors_;
                    current_.attributes.back().name += "\xEF\xBF\xBD";
                } else {
                    current_.attributes.back().name.push_back(util::ascii_lower(c));
                }
                break;
            }
            case State::kAfterAttributeName: {
                if (util::is_ascii_whitespace(c)) {
                    break;
                } else if (c == '/') {
                    flush_pending_attribute();
                    state_ = State::kSelfClosingStartTag;
                } else if (c == '=') {
                    state_ = State::kBeforeAttributeValue;
                } else if (c == '>') {
                    return emit_tag();
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;
                } else {
                    begin_attribute();
                    reconsume(State::kAttributeName);
                }
                break;
            }
            case State::kBeforeAttributeValue: {
                if (util::is_ascii_whitespace(c)) {
                    break;
                } else if (c == '"') {
                    state_ = State::kAttributeValueDoubleQuoted;
                } else if (c == '\'') {
                    state_ = State::kAttributeValueSingleQuoted;
                } else if (c == '>') {
                    ++parse_errors_;
                    return emit_tag();
                } else {
                    reconsume(State::kAttributeValueUnquoted);
                }
                break;
            }
            case State::kAttributeValueDoubleQuoted:
            case State::kAttributeValueSingleQuoted: {
                const char quote =
                    state_ == State::kAttributeValueDoubleQuoted ? '"' : '\'';
                if (c == quote) {
                    state_ = State::kAfterAttributeValueQuoted;
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;
                } else if (c == '&') {
                    if (attr_open_) {
                        append_char_ref(current_.attributes.back().value, /*in_attribute=*/true);
                    }
                } else if (c == '\r') {
                    if (peek() == '\n') ++pos_;
                    append_to_current_attr_value('\n');
                } else {
                    append_to_current_attr_value(c);
                }
                break;
            }
            case State::kAttributeValueUnquoted: {
                if (util::is_ascii_whitespace(c)) {
                    flush_pending_attribute();
                    state_ = State::kBeforeAttributeName;
                } else if (c == '&') {
                    if (attr_open_) {
                        append_char_ref(current_.attributes.back().value, /*in_attribute=*/true);
                    }
                } else if (c == '>') {
                    return emit_tag();
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;
                } else {
                    append_to_current_attr_value(c);
                }
                break;
            }
            case State::kAfterAttributeValueQuoted: {
                if (util::is_ascii_whitespace(c)) {
                    flush_pending_attribute();
                    state_ = State::kBeforeAttributeName;
                } else if (c == '/') {
                    flush_pending_attribute();
                    state_ = State::kSelfClosingStartTag;
                } else if (c == '>') {
                    return emit_tag();
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;
                } else {
                    ++parse_errors_;
                    flush_pending_attribute();
                    reconsume(State::kBeforeAttributeName);
                }
                break;
            }
            case State::kSelfClosingStartTag: {
                if (c == '>') {
                    current_.self_closing = true;
                    return emit_tag();
                } else if (at_eof) {
                    ++parse_errors_;
                    state_ = State::kData;
                } else {
                    ++parse_errors_;
                    reconsume(State::kBeforeAttributeName);
                }
                break;
            }
            case State::kMarkupDeclarationOpen: {
                // The main loop already consumed the char after '!'; rewind so
                // multi-char lookahead starts immediately after "<!".
                if (pos_ > 0) --pos_;
                if (consume_if("--")) {
                    current_ = Token{};
                    current_.type = TokenType::kComment;
                    state_ = State::kCommentStart;
                } else if (consume_if("DOCTYPE", /*case_insensitive=*/true)) {
                    current_ = Token{};
                    current_.type = TokenType::kDoctype;
                    state_ = State::kDoctype;
                } else {
                    ++parse_errors_;
                    current_ = Token{};
                    current_.type = TokenType::kComment;
                    state_ = State::kBogusComment;
                }
                break;
            }
            case State::kBogusComment: {
                if (c == '>' || at_eof) {
                    return emit_comment();
                }
                if (c == '\0') {
                    current_.data += "\xEF\xBF\xBD";
                } else {
                    current_.data.push_back(c);
                }
                break;
            }
            case State::kCommentStart: {
                if (c == '-') {
                    state_ = State::kCommentStartDash;
                } else if (c == '>') {
                    ++parse_errors_;  // <!-->
                    return emit_comment();
                } else {
                    reconsume(State::kComment);
                }
                break;
            }
            case State::kCommentStartDash: {
                if (c == '-') {
                    state_ = State::kCommentEnd;
                } else if (c == '>') {
                    ++parse_errors_;  // <!--->
                    return emit_comment();
                } else if (at_eof) {
                    return emit_comment();
                } else {
                    current_.data.push_back('-');
                    reconsume(State::kComment);
                }
                break;
            }
            case State::kComment: {
                if (c == '-') {
                    state_ = State::kCommentEndDash;
                } else if (at_eof) {
                    return emit_comment();
                } else if (c == '\r') {
                    if (peek() == '\n') ++pos_;
                    current_.data.push_back('\n');
                } else if (c == '\0') {
                    current_.data += "\xEF\xBF\xBD";
                } else {
                    current_.data.push_back(c);
                }
                break;
            }
            case State::kCommentEndDash: {
                if (c == '-') {
                    state_ = State::kCommentEnd;
                } else if (at_eof) {
                    current_.data.push_back('-');
                    return emit_comment();
                } else {
                    current_.data.push_back('-');
                    reconsume(State::kComment);
                }
                break;
            }
            case State::kCommentEnd: {
                if (c == '>') {
                    return emit_comment();
                } else if (c == '!') {
                    state_ = State::kCommentEndBang;
                } else if (c == '-') {
                    current_.data.push_back('-');
                } else if (at_eof) {
                    current_.data += "--";
                    return emit_comment();
                } else {
                    current_.data += "--";
                    reconsume(State::kComment);
                }
                break;
            }
            case State::kCommentEndBang: {
                if (c == '>') {
                    ++parse_errors_;  // --!>
                    return emit_comment();
                } else if (at_eof) {
                    current_.data += "--!";
                    return emit_comment();
                } else if (c == '-') {
                    current_.data += "--!";
                    state_ = State::kCommentEndDash;
                } else {
                    current_.data += "--!";
                    reconsume(State::kComment);
                }
                break;
            }
            case State::kDoctype: {
                if (util::is_ascii_whitespace(c)) {
                    state_ = State::kBeforeDoctypeName;
                } else if (c == '>' || at_eof) {
                    current_.force_quirks = true;
                    return emit_doctype();
                } else {
                    reconsume(State::kBeforeDoctypeName);
                }
                break;
            }
            case State::kBeforeDoctypeName: {
                if (util::is_ascii_whitespace(c)) {
                    break;
                } else if (c == '>' || at_eof) {
                    current_.force_quirks = true;
                    return emit_doctype();
                } else {
                    current_.name.push_back(util::ascii_lower(c));
                    state_ = State::kDoctypeName;
                }
                break;
            }
            case State::kDoctypeName: {
                if (util::is_ascii_whitespace(c)) {
                    state_ = State::kAfterDoctypeName;
                } else if (c == '>' || at_eof) {
                    return emit_doctype();
                } else {
                    current_.name.push_back(util::ascii_lower(c));
                }
                break;
            }
            case State::kAfterDoctypeName: {
                if (c == '>' || at_eof) {
                    return emit_doctype();
                }
                // Ignore PUBLIC/SYSTEM identifiers (simplified quirks heuristic).
                break;
            }
        }
    }
}

}  // namespace toy::html

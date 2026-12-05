// Phase 2 — Hand-written HTML5 subset Tokenizer (WHATWG HTML §13.2.5).
//
// Pull-based API: TreeBuilder calls next_token() and, upon opening raw-text /
// RCDATA elements (style/script/title/textarea/...), calls set_content_model()
// so the tokenizer treats markup as text until the matching end tag.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "toy/dom/document.hpp"

namespace toy::html {

enum class TokenType {
    kDoctype,
    kStartTag,
    kEndTag,
    kComment,
    kCharacter,
    kEof,
};

struct Token {
    TokenType type = TokenType::kEof;
    std::string name;                       // tag name / doctype name (lowercased)
    std::vector<dom::Attribute> attributes; // start tags only (deduplicated)
    std::string data;                       // character run / comment data
    bool self_closing = false;
    bool force_quirks = false;
    bool duplicate_attr_dropped = false;    // start tag had duplicate attribute names
};

enum class ContentModel {
    kNormal,      // Data state
    kRawText,     // style, xmp, iframe, noembed, noframes (no entity decoding)
    kRcData,      // title, textarea (entity decoding enabled)
    kScriptData,  // script (no entity decoding)
};

class Tokenizer {
public:
    explicit Tokenizer(std::string_view input);

    // Called by TreeBuilder right after a start tag token is emitted.
    void set_content_model(ContentModel model, std::string_view tag_name);

    Token next_token();

    size_t parse_errors() const { return parse_errors_; }
    size_t offset() const { return pos_; }

private:
    enum class State {
        kData,
        kTagOpen,
        kEndTagOpen,
        kTagName,
        kBeforeAttributeName,
        kAttributeName,
        kAfterAttributeName,
        kBeforeAttributeValue,
        kAttributeValueDoubleQuoted,
        kAttributeValueSingleQuoted,
        kAttributeValueUnquoted,
        kAfterAttributeValueQuoted,
        kSelfClosingStartTag,
        kMarkupDeclarationOpen,
        kBogusComment,
        kCommentStart,
        kCommentStartDash,
        kComment,
        kCommentEndDash,
        kCommentEnd,
        kCommentEndBang,
        kDoctype,
        kBeforeDoctypeName,
        kDoctypeName,
        kAfterDoctypeName,
    };

    bool eof() const { return pos_ >= input_.size(); }
    char peek(size_t lookahead = 0) const;
    char consume();
    bool consume_if(std::string_view literal, bool case_insensitive = false);
    // Step back over the character just returned by consume() (only called when !eof()).
    void reconsume(State s) {
        state_ = s;
        if (pos_ > 0) --pos_;
    }

    void start_tag(bool is_end);
    void begin_attribute();
    void finish_attribute();
    void append_to_current_attr_value(char c);
    void append_char_ref(std::string& sink, bool in_attribute);
    void flush_pending_attribute();
    bool is_appropriate_end_tag(std::string_view name) const;

    // Scans raw text / RCDATA / script data until an appropriate end tag.
    Token scan_text_content();

    std::string_view input_;
    size_t pos_ = 0;
    State state_ = State::kData;
    ContentModel content_model_ = ContentModel::kNormal;
    std::string raw_end_tag_;
    size_t parse_errors_ = 0;

    Token current_{};
    bool attr_open_ = false;
    bool emitted_eof_ = false;
};

}  // namespace toy::html

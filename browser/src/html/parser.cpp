#include "toy/html/parser.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "toy/util/profile.hpp"
#include "toy/util/string.hpp"

namespace toy::html {

namespace {

bool is_void_element(std::string_view tag) {
    static constexpr std::string_view kTags[] = {
        "area", "base", "br", "col", "embed", "hr", "img",
        "input", "link", "meta", "param", "source", "track", "wbr"};
    return std::find(std::begin(kTags), std::end(kTags), tag) != std::end(kTags);
}

bool is_heading(std::string_view tag) {
    return tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
}

bool is_raw_text_element(std::string_view tag) {
    return tag == "style" || tag == "xmp" || tag == "iframe" || tag == "noembed" ||
           tag == "noframes";
}

bool is_rcdata_element(std::string_view tag) {
    return tag == "title" || tag == "textarea";
}

bool is_formatting_element(std::string_view tag) {
    static constexpr std::string_view kTags[] = {
        "a", "b", "big", "code", "em", "font", "i", "nobr",
        "s", "small", "strike", "strong", "tt", "u"};
    return std::find(std::begin(kTags), std::end(kTags), tag) != std::end(kTags);
}

// WHATWG §13.2.4.2 "special" category (HTML namespace subset).
bool is_special_element(std::string_view tag) {
    static constexpr std::string_view kTags[] = {
        "address", "applet", "area", "article", "aside", "base", "basefont", "bgsound",
        "blockquote", "body", "br", "button", "caption", "center", "col", "colgroup",
        "dd", "details", "dir", "div", "dl", "dt", "embed", "fieldset", "figcaption",
        "figure", "footer", "form", "frame", "frameset", "h1", "h2", "h3", "h4", "h5",
        "h6", "head", "header", "hgroup", "hr", "html", "iframe", "img", "input",
        "keygen", "li", "link", "listing", "main", "marquee", "menu", "meta", "nav",
        "noembed", "noframes", "noscript", "object", "ol", "p", "param", "plaintext",
        "pre", "script", "search", "section", "select", "source", "style", "summary",
        "table", "tbody", "td", "template", "textarea", "tfoot", "th", "thead", "title",
        "tr", "track", "ul", "wbr", "xmp"};
    return std::find(std::begin(kTags), std::end(kTags), tag) != std::end(kTags);
}

// Closes an open <p> in button scope (WHATWG §13.2.6.4.7 start tag rules).
bool closes_p_element(std::string_view tag) {
    static constexpr std::string_view kTags[] = {
        "address", "article", "aside", "blockquote", "center", "details", "dialog",
        "dir", "div", "dl", "fieldset", "figcaption", "figure", "footer", "form",
        "h1", "h2", "h3", "h4", "h5", "h6", "header", "hgroup", "hr", "listing",
        "main", "menu", "nav", "ol", "p", "plaintext", "pre", "search", "section",
        "summary", "table", "ul", "xmp"};
    return std::find(std::begin(kTags), std::end(kTags), tag) != std::end(kTags);
}

bool is_all_whitespace(std::string_view s) {
    return std::all_of(s.begin(), s.end(), util::is_ascii_whitespace);
}

bool is_implied_end_tag(std::string_view tag, bool thorough) {
    if (tag == "dd" || tag == "dt" || tag == "li" || tag == "optgroup" ||
        tag == "option" || tag == "p" || tag == "rb" || tag == "rp" || tag == "rt" ||
        tag == "rtc") {
        return true;
    }
    return thorough && (tag == "tbody" || tag == "td" || tag == "tfoot" || tag == "th" ||
                        tag == "thead" || tag == "tr");
}

bool is_table_context_tag(std::string_view tag) {
    return tag == "table" || tag == "tbody" || tag == "thead" || tag == "tfoot" || tag == "tr";
}

bool is_table_related_start(std::string_view tag) {
    return tag == "caption" || tag == "col" || tag == "colgroup" || tag == "tbody" ||
           tag == "td" || tag == "tfoot" || tag == "th" || tag == "thead" || tag == "tr";
}

}  // namespace

TreeBuilder::TreeBuilder(std::string_view source, ParserOptions options)
    : tokenizer_(source), doc_(), options_(options) {}

dom::Document TreeBuilder::parse() {
    profile::ScopedTimer timer(&profile::PipelineProfile::html_parse_ms);
    for (;;) {
        Token token = tokenizer_.next_token();
        bool reprocess = true;
        size_t steps = 0;
        while (reprocess) {
            if (++steps > 16) break;  // safety guard; modes only move forward
            reprocess = dispatch(token);
        }
        // WHATWG §13.2.6: EOF is itself dispatched through insertion modes so
        // empty/truncated documents still synthesize <html><head></head><body>.
        if (token.type == TokenType::kEof) break;
    }
    parse_errors_ += tokenizer_.parse_errors();
    return std::move(doc_);
}

bool TreeBuilder::dispatch(const Token& token) {
    if (mode_ == InsertionMode::kText) {
        if (token.type == TokenType::kCharacter) {
            insert_text(token.data);
            return false;
        }
        if (token.type == TokenType::kEndTag) {
            if (!stack_.empty()) stack_.pop_back();
            mode_ = original_mode_;
            return false;
        }
        // Unexpected markup inside raw text shouldn't happen; recover to original mode.
        if (!stack_.empty()) stack_.pop_back();
        mode_ = original_mode_;
        return true;
    }
    switch (mode_) {
        case InsertionMode::kInitial: return in_initial(token);
        case InsertionMode::kBeforeHtml: return in_before_html(token);
        case InsertionMode::kBeforeHead: return in_before_head(token);
        case InsertionMode::kInHead: return in_head(token);
        case InsertionMode::kAfterHead: return in_after_head(token);
        case InsertionMode::kInBody: return in_body(token);
        case InsertionMode::kText: return false;  // handled above
        case InsertionMode::kAfterBody: return in_after_body(token);
        case InsertionMode::kAfterAfterBody:
            if (token.type == TokenType::kComment) {
                insert_comment(token.data, doc_.root());
                return false;
            }
            mode_ = InsertionMode::kInBody;
            return true;
    }
    return false;
}

bool TreeBuilder::in_initial(const Token& t) {
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) return false;
    if (t.type == TokenType::kDoctype) {
        quirks_mode_ = t.force_quirks;
        mode_ = InsertionMode::kBeforeHtml;
        return false;
    }
    if (t.type == TokenType::kComment) {
        insert_comment(t.data, doc_.root());
        return false;
    }
    // Missing DOCTYPE triggers quirks mode (WHATWG "anything else" in initial mode).
    quirks_mode_ = true;
    mode_ = InsertionMode::kBeforeHtml;
    return true;
}

bool TreeBuilder::in_before_html(const Token& t) {
    if (t.type == TokenType::kDoctype) return false;
    if (t.type == TokenType::kComment) {
        insert_comment(t.data, doc_.root());
        return false;
    }
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) return false;
    if (t.type == TokenType::kStartTag && t.name == "html") {
        html_ = insert_element(t);
        mode_ = InsertionMode::kBeforeHead;
        return false;
    }
    if (t.type == TokenType::kEndTag && t.name != "head" && t.name != "body" &&
        t.name != "html" && t.name != "br") {
        return false;
    }
    Token implicit;
    implicit.type = TokenType::kStartTag;
    implicit.name = "html";
    html_ = insert_element(implicit);
    mode_ = InsertionMode::kBeforeHead;
    return true;
}

bool TreeBuilder::in_before_head(const Token& t) {
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) return false;
    if (t.type == TokenType::kComment) {
        insert_comment(t.data);
        return false;
    }
    if (t.type == TokenType::kStartTag && t.name == "html") return in_body(t);
    if (t.type == TokenType::kStartTag && t.name == "head") {
        head_ = insert_element(t);
        mode_ = InsertionMode::kInHead;
        return false;
    }
    if (t.type == TokenType::kEndTag && t.name != "head" && t.name != "body" &&
        t.name != "html" && t.name != "br") {
        return false;
    }
    head_ = insert_element_for("head");
    mode_ = InsertionMode::kInHead;
    return true;
}

bool TreeBuilder::in_head(const Token& t) {
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) {
        insert_text(t.data);
        return false;
    }
    if (t.type == TokenType::kComment) {
        insert_comment(t.data);
        return false;
    }
    if (t.type == TokenType::kStartTag) {
        const std::string_view tag = t.name;
        if (tag == "html") return in_body(t);
        if (tag == "base" || tag == "basefont" || tag == "bgsound" || tag == "link" ||
            tag == "meta") {
            insert_element(t, /*push=*/false);
            return false;
        }
        if (tag == "title") {
            insert_element(t);
            enter_text_mode(ContentModel::kRcData, mode_);
            return false;
        }
        if (tag == "style" || tag == "noframes" ||
            (tag == "noscript" && options_.scripting_enabled)) {
            insert_element(t);
            // Return to the caller's mode: in_body delegates <style> here, and
            // WHATWG restores the original insertion mode after </style>.
            enter_text_mode(ContentModel::kRawText, mode_);
            return false;
        }
        if (tag == "script") {
            insert_element(t);
            enter_text_mode(ContentModel::kScriptData, mode_);
            return false;
        }
        if (tag == "head") {
            ++parse_errors_;
            return false;
        }
    }
    if (t.type == TokenType::kEndTag) {
        if (t.name == "head") {
            if (!stack_.empty()) stack_.pop_back();
            mode_ = InsertionMode::kAfterHead;
            return false;
        }
        if (t.name != "body" && t.name != "html" && t.name != "br") return false;
    }
    if (current_tag() == "head" && !stack_.empty()) stack_.pop_back();
    mode_ = InsertionMode::kAfterHead;
    return true;
}

bool TreeBuilder::in_after_head(const Token& t) {
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) {
        insert_text(t.data);
        return false;
    }
    if (t.type == TokenType::kComment) {
        insert_comment(t.data);
        return false;
    }
    if (t.type == TokenType::kStartTag) {
        if (t.name == "html") return in_body(t);
        if (t.name == "body") {
            body_ = insert_element(t);
            mode_ = InsertionMode::kInBody;
            return false;
        }
        if (t.name == "base" || t.name == "link" || t.name == "meta" || t.name == "style" ||
            t.name == "title" || t.name == "script") {
            // WHATWG: process using "in head" with head temporarily pushed.
            stack_.push_back(head_);
            in_head(t);
            if (!stack_.empty() && stack_.back() == head_) stack_.pop_back();
            else {
                auto it = std::find(stack_.begin(), stack_.end(), head_);
                if (it != stack_.end()) stack_.erase(it);
            }
            return false;
        }
        if (t.name == "head") return false;
    }
    if (t.type == TokenType::kEndTag && t.name != "body" && t.name != "html" && t.name != "br") {
        return false;
    }
    body_ = insert_element_for("body");
    mode_ = InsertionMode::kInBody;
    return true;
}

bool TreeBuilder::in_body(const Token& t) {
    switch (t.type) {
        case TokenType::kCharacter:
            if (!t.data.empty()) reconstruct_formatting();
            insert_text(t.data);
            return false;
        case TokenType::kComment:
            insert_comment(t.data);
            return false;
        case TokenType::kDoctype:
            return false;
        case TokenType::kStartTag:
            handle_start_tag_in_body(t);
            return false;
        case TokenType::kEndTag:
            handle_end_tag_in_body(t);
            return false;
        case TokenType::kEof:
            return false;
    }
    return false;
}

bool TreeBuilder::in_after_body(const Token& t) {
    if (t.type == TokenType::kCharacter && is_all_whitespace(t.data)) return in_body(t);
    if (t.type == TokenType::kComment) {
        insert_comment(t.data, html_);
        return false;
    }
    if (t.type == TokenType::kEndTag && t.name == "html") {
        mode_ = InsertionMode::kAfterAfterBody;
        return false;
    }
    // Anything else after </body> reopens "in body" processing (WHATWG rule).
    ++parse_errors_;
    mode_ = InsertionMode::kInBody;
    return true;
}

void TreeBuilder::enter_text_mode(ContentModel model, InsertionMode return_mode) {
    original_mode_ = return_mode;
    mode_ = InsertionMode::kText;
    tokenizer_.set_content_model(model, current_tag());
}

void TreeBuilder::handle_start_tag_in_body(const Token& t) {
    const std::string_view tag = t.name;

    if (tag == "html") {
        if (html_) merge_missing_attributes(html_, t.attributes);
        return;
    }
    if (tag == "body") {
        if (body_) {
            merge_missing_attributes(body_, t.attributes);
        } else {
            body_ = insert_element(t);
        }
        return;
    }
    if (tag == "head") return;

    // Head-only elements appearing inside body are still honored (browsers do this).
    if (tag == "base" || tag == "link" || tag == "meta") {
        insert_element(t, /*push=*/false);
        return;
    }
    if (tag == "title" || is_rcdata_element(tag)) {
        insert_element(t);
        if (tag == "textarea") skip_next_lf_ = true;
        enter_text_mode(ContentModel::kRcData, InsertionMode::kInBody);
        return;
    }
    if (tag == "script") {
        insert_element(t);
        enter_text_mode(ContentModel::kScriptData, InsertionMode::kInBody);
        return;
    }
    if (is_raw_text_element(tag) || (tag == "noscript" && options_.scripting_enabled)) {
        insert_element(t);
        enter_text_mode(ContentModel::kRawText, InsertionMode::kInBody);
        return;
    }

    if (closes_p_element(tag) && in_scope(Scope::kButton, "p")) {
        close_p_element();
    }

    if (tag == "li") {
        // Scan backwards for an open <li> before hitting a list/special boundary.
        for (size_t i = stack_.size(); i-- > 0;) {
            const std::string_view open = doc_.tag_name(stack_[i]);
            if (open == "li") {
                generate_implied_end_tags("li");
                while (!stack_.empty()) {
                    const dom::NodeId popped = stack_.back();
                    stack_.pop_back();
                    if (doc_.tag_name(popped) == "li") break;
                }
                break;
            }
            if (is_special_element(open) && open != "address" && open != "div" && open != "p") {
                break;
            }
        }
        if (in_scope(Scope::kButton, "p")) close_p_element();
        insert_element(t);
        return;
    }
    if (tag == "dd" || tag == "dt") {
        for (size_t i = stack_.size(); i-- > 0;) {
            const std::string_view open = doc_.tag_name(stack_[i]);
            if (open == "dd" || open == "dt") {
                generate_implied_end_tags(open);
                while (!stack_.empty()) {
                    const std::string_view popped = doc_.tag_name(stack_.back());
                    stack_.pop_back();
                    if (popped == "dd" || popped == "dt") break;
                }
                break;
            }
            if (is_special_element(open) && open != "address" && open != "div" && open != "p") {
                break;
            }
        }
        if (in_scope(Scope::kButton, "p")) close_p_element();
        insert_element(t);
        return;
    }
    if (is_heading(tag) && is_heading(current_tag())) {
        stack_.pop_back();  // <h1>a<h2>b closes h1
    }
    if (tag == "pre" || tag == "listing") {
        skip_next_lf_ = true;
    }
    if (tag == "form") {
        for (dom::NodeId id : stack_) {
            if (doc_.tag_name(id) == "form") return;  // nested <form> ignored
        }
    }

    if (tag == "a") {
        // WHATWG: an <a> start tag closes any active <a> first.
        for (auto it = active_formatting_.rbegin(); it != active_formatting_.rend(); ++it) {
            if (!it->has_value()) break;
            if ((*it)->tag == "a") {
                close_formatting_element("a");
                break;
            }
        }
    }

    if (tag == "button") {
        if (in_scope(Scope::kDefault, "button")) {
            generate_implied_end_tags();
            pop_until("button");
        }
        reconstruct_formatting();
        insert_element(t);
        push_formatting_marker();
        return;
    }

    if (tag == "option") {
        if (current_tag() == "option") stack_.pop_back();
        reconstruct_formatting();
        insert_element(t);
        return;
    }
    if (tag == "optgroup") {
        if (current_tag() == "option") stack_.pop_back();
        if (current_tag() == "optgroup") stack_.pop_back();
        insert_element(t);
        return;
    }

    // Table structure with implicit tbody/tr insertion (WHATWG "in table" rules).
    if (tag == "table") {
        insert_element(t);
        return;
    }
    if (is_table_related_start(tag)) {
        if (tag == "td" || tag == "th") {
            clear_stack_to_context({"tr", "table", "tbody", "thead", "tfoot", "html"});
            if (current_tag() != "tr") insert_element_for("tr");
            insert_element(t);
            push_formatting_marker();
        } else if (tag == "tr") {
            clear_stack_to_context({"table", "tbody", "thead", "tfoot", "html"});
            if (current_tag() == "table") insert_element_for("tbody");
            clear_stack_to_context({"table", "tbody", "thead", "tfoot", "html"});
            insert_element(t);
        } else if (tag == "tbody" || tag == "thead" || tag == "tfoot") {
            clear_stack_to_context({"table", "html"});
            insert_element(t);
        } else if (tag == "col") {
            clear_stack_to_context({"table", "colgroup", "html"});
            if (current_tag() == "table") insert_element_for("colgroup");
            insert_element(t, /*push=*/false);
        } else {
            // caption / colgroup
            clear_stack_to_context({"table", "html"});
            insert_element(t);
            if (tag == "caption") push_formatting_marker();
        }
        return;
    }

    if (is_void_element(tag)) {
        reconstruct_formatting();
        insert_element(t, /*push=*/false);
        return;
    }

    if (is_special_element(tag) && !is_formatting_element(tag)) {
        // Block containers do NOT reconstruct inline formatting inside themselves
        // during start-tag handling, but AFE entries stay alive for their children.
        insert_element(t);
        return;
    }

    reconstruct_formatting();
    const dom::NodeId el = insert_element(t);
    if (is_formatting_element(tag)) {
        // Noah's Ark clause: at most 3 identical formatting entries after last marker.
        size_t matches = 0;
        std::optional<size_t> oldest;
        for (size_t i = active_formatting_.size(); i-- > 0;) {
            const auto& entry = active_formatting_[i];
            if (!entry) break;
            if (entry->tag == tag && entry->attributes == t.attributes) {
                if (!oldest) oldest = i;
                if (++matches == 3) {
                    active_formatting_.erase(active_formatting_.begin() + *oldest);
                    break;
                }
            }
        }
        active_formatting_.push_back(FormattingEntry{el, std::string(tag), t.attributes});
    }
}

void TreeBuilder::handle_end_tag_in_body(const Token& t) {
    const std::string_view tag = t.name;
    if (tag == "body") {
        if (in_scope(Scope::kDefault, "body")) mode_ = InsertionMode::kAfterBody;
        return;
    }
    if (tag == "html") {
        if (in_scope(Scope::kDefault, "body")) {
            mode_ = InsertionMode::kAfterBody;
            // Reprocess </html> in after-body on the next token boundary; handled
            // directly here to avoid an extra loop turn.
            mode_ = InsertionMode::kAfterAfterBody;
        }
        return;
    }
    if (tag == "br") {
        // WHATWG: "</br>" is treated as "<br>".
        Token as_start = t;
        as_start.type = TokenType::kStartTag;
        handle_start_tag_in_body(as_start);
        return;
    }
    if (tag == "p") {
        if (!in_scope(Scope::kButton, "p")) {
            insert_element_for("p", /*push=*/true);
        }
        close_p_element();
        return;
    }
    if (tag == "li") {
        if (!in_scope(Scope::kListItem, "li")) return;
        generate_implied_end_tags("li");
        pop_until("li");
        return;
    }
    if (tag == "dd" || tag == "dt") {
        if (!in_scope(Scope::kDefault, tag)) return;
        generate_implied_end_tags(tag);
        pop_until(tag);
        return;
    }
    if (is_heading(tag)) {
        if (!in_scope_pred(Scope::kDefault, is_heading)) return;
        generate_implied_end_tags();
        while (!stack_.empty()) {
            const dom::NodeId popped = stack_.back();
            stack_.pop_back();
            if (is_heading(doc_.tag_name(popped))) break;
        }
        return;
    }
    if (tag == "form") {
        // Simplified form end tag (no <template>): pop <form> if in scope.
        if (!in_scope(Scope::kDefault, "form")) return;
        generate_implied_end_tags();
        pop_until("form");
        return;
    }
    // WHATWG block container end tags: generate implied end tags (closes open
    // <li>/<p>/<dd>/<dt>) and pop through the matching block if in scope.
    static constexpr std::string_view kBlockEndTags[] = {
        "address", "article", "aside", "blockquote", "center", "details", "dialog",
        "dir", "div", "dl", "fieldset", "figcaption", "figure", "footer", "header",
        "hgroup", "listing", "main", "menu", "nav", "ol", "pre", "search",
        "section", "summary", "ul"};
    if (std::find(std::begin(kBlockEndTags), std::end(kBlockEndTags), tag) !=
        std::end(kBlockEndTags)) {
        if (!in_scope(Scope::kDefault, tag)) return;
        generate_implied_end_tags();
        pop_until(tag);
        return;
    }
    if (tag == "button" || tag == "caption" || tag == "marquee" || tag == "object" ||
        tag == "applet") {
        if (!in_scope(Scope::kDefault, tag)) return;
        generate_implied_end_tags();
        pop_until(tag);
        clear_formatting_to_marker();
        return;
    }
    if (tag == "td" || tag == "th") {
        if (!in_scope(Scope::kTable, tag)) return;
        generate_implied_end_tags(tag, /*thorough=*/true);
        pop_until(tag);
        clear_formatting_to_marker();
        return;
    }
    if (tag == "tr" || tag == "tbody" || tag == "thead" || tag == "tfoot" || tag == "table") {
        if (!in_scope(Scope::kTable, tag)) return;
        // WHATWG §13.2.6.2: always exclude the tag being closed, otherwise a
        // thorough pass pops `tr`/`tbody` itself and pop_until drains the stack!
        generate_implied_end_tags(tag, /*thorough=*/true);
        pop_until(tag);
        return;
    }
    if (is_formatting_element(tag)) {
        close_formatting_element(tag);
        return;
    }

    // WHATWG "any other end tag": walk down stack; stop if a special element
    // other than the matching tag is encountered first (stray end tag ignored).
    for (size_t i = stack_.size(); i-- > 0;) {
        const std::string_view open = doc_.tag_name(stack_[i]);
        if (open == tag) {
            generate_implied_end_tags(tag);
            while (stack_.size() > i) stack_.pop_back();
            return;
        }
        if (is_special_element(open)) {
            ++parse_errors_;
            return;
        }
    }
}

dom::NodeId TreeBuilder::current_node() const {
    return stack_.empty() ? doc_.root() : stack_.back();
}

std::string_view TreeBuilder::current_tag() const {
    return doc_.tag_name(current_node());
}

TreeBuilder::InsertionPoint TreeBuilder::insertion_location(bool foster_parenting) const {
    return insertion_location_for(current_node(), foster_parenting);
}

TreeBuilder::InsertionPoint TreeBuilder::insertion_location_for(dom::NodeId target,
                                                                bool foster_parenting) const {
    if (foster_parenting && is_table_context_tag(doc_.tag_name(target))) {
        for (size_t i = stack_.size(); i-- > 0;) {
            if (doc_.tag_name(stack_[i]) == "table") {
                const dom::NodeId table = stack_[i];
                const dom::NodeId table_parent = doc_.parent(table);
                if (table_parent) return InsertionPoint{table_parent, table};
                if (i > 0) return InsertionPoint{stack_[i - 1], dom::kNullNode};
                break;
            }
        }
    }
    return InsertionPoint{target, dom::kNullNode};
}

dom::NodeId TreeBuilder::create_element_copy(const dom::ElementData& source) {
    const dom::NodeId el = doc_.create_element(source.tag_name);
    for (const auto& a : source.attributes) doc_.set_attribute(el, a.name, a.value);
    return el;
}

dom::NodeId TreeBuilder::insert_element(const Token& t, bool push, bool foster) {
    const dom::NodeId el = doc_.create_element(t.name);
    for (const auto& attr : t.attributes) {
        doc_.set_attribute(el, attr.name, attr.value);
    }
    const InsertionPoint loc = insertion_location(foster);
    if (loc.before) {
        doc_.insert_before(loc.parent, el, loc.before);
    } else {
        doc_.append_child(loc.parent, el);
    }
    if (push) {
        if (stack_.size() < options_.max_open_elements) {
            stack_.push_back(el);
        } else {
            ++parse_errors_;  // depth cap: attach element without growing open stack
        }
    }
    return el;
}

dom::NodeId TreeBuilder::insert_element_for(std::string_view tag, bool push) {
    Token t;
    t.type = TokenType::kStartTag;
    t.name = tag;
    return insert_element(t, push);
}

void TreeBuilder::insert_text(std::string_view text) {
    if (skip_next_lf_) {
        skip_next_lf_ = false;
        if (!text.empty() && text.front() == '\n') text.remove_prefix(1);
        if (text.empty()) return;
    }
    // Foster parenting for non-whitespace character tokens in table contexts.
    const bool foster = !is_all_whitespace(text) && is_table_context_tag(current_tag());
    const InsertionPoint loc = insertion_location(foster);
    if (!loc.before) {
        if (const dom::NodeId last = doc_.last_child(loc.parent); last && doc_.as_text(last)) {
            doc_.as_text(last)->data.append(text);
            doc_.mark_dirty(last, dom::DirtyFlags::kAll);
            return;
        }
    }
    const dom::NodeId node = doc_.create_text(text);
    if (loc.before) {
        doc_.insert_before(loc.parent, node, loc.before);
    } else {
        doc_.append_child(loc.parent, node);
    }
}

void TreeBuilder::insert_comment(std::string_view data, dom::NodeId target) {
    if (!target) target = current_node();
    doc_.append_child(target, doc_.create_comment(data));
}

void TreeBuilder::merge_missing_attributes(dom::NodeId target,
                                           const std::vector<dom::Attribute>& attrs) {
    for (const auto& a : attrs) {
        if (!doc_.has_attribute(target, a.name)) doc_.set_attribute(target, a.name, a.value);
    }
}

bool TreeBuilder::is_scope_boundary(Scope scope, std::string_view tag) {
    if (tag == "applet" || tag == "caption" || tag == "html" || tag == "table" ||
        tag == "td" || tag == "th" || tag == "marquee" || tag == "object" ||
        tag == "template") {
        return true;
    }
    if ((scope == Scope::kListItem) && (tag == "ol" || tag == "ul")) return true;
    if ((scope == Scope::kButton) && tag == "button") return true;
    if (scope == Scope::kTable) return tag == "table" || tag == "html" || tag == "template";
    return false;
}

bool TreeBuilder::in_scope(Scope scope, std::string_view tag) const {
    for (size_t i = stack_.size(); i-- > 0;) {
        const std::string_view open = doc_.tag_name(stack_[i]);
        if (open == tag) return true;
        if (is_scope_boundary(scope, open)) return false;
    }
    return false;
}

bool TreeBuilder::in_scope_pred(Scope scope, bool (*pred)(std::string_view)) const {
    for (size_t i = stack_.size(); i-- > 0;) {
        const std::string_view open = doc_.tag_name(stack_[i]);
        if (pred(open)) return true;
        if (is_scope_boundary(scope, open)) return false;
    }
    return false;
}

void TreeBuilder::generate_implied_end_tags(std::string_view except, bool thorough) {
    while (!stack_.empty()) {
        const std::string_view tag = current_tag();
        if (tag != except && is_implied_end_tag(tag, thorough)) {
            stack_.pop_back();
        } else {
            break;
        }
    }
}

void TreeBuilder::close_p_element() {
    generate_implied_end_tags("p");
    pop_until("p");
}

void TreeBuilder::pop_until(std::string_view tag) {
    // Never drain <html> off the open-elements stack even on malformed input.
    while (!stack_.empty()) {
        const dom::NodeId popped = stack_.back();
        if (doc_.tag_name(popped) == tag) {
            stack_.pop_back();
            break;
        }
        if (doc_.tag_name(popped) == "html") break;
        stack_.pop_back();
    }
}

void TreeBuilder::clear_stack_to_context(std::initializer_list<std::string_view> stop_tags) {
    while (!stack_.empty()) {
        const std::string_view tag = current_tag();
        if (std::find(stop_tags.begin(), stop_tags.end(), tag) != stop_tags.end()) break;
        stack_.pop_back();
    }
}

void TreeBuilder::reconstruct_formatting() {
    if (active_formatting_.empty()) return;
    auto on_stack = [&](dom::NodeId id) {
        return std::find(stack_.begin(), stack_.end(), id) != stack_.end();
    };
    size_t i = active_formatting_.size();
    if (!active_formatting_.back() || on_stack(active_formatting_.back()->node)) return;
    while (i > 0) {
        const auto& entry = active_formatting_[i - 1];
        if (!entry || on_stack(entry->node)) break;
        --i;
    }
    for (; i < active_formatting_.size(); ++i) {
        auto& entry = *active_formatting_[i];
        Token t;
        t.type = TokenType::kStartTag;
        t.name = entry.tag;
        t.attributes = entry.attributes;
        entry.node = insert_element(t, /*push=*/true);
    }
}

void TreeBuilder::push_formatting_marker() {
    active_formatting_.push_back(std::nullopt);
}

void TreeBuilder::clear_formatting_to_marker() {
    while (!active_formatting_.empty()) {
        const bool was_marker = !active_formatting_.back().has_value();
        active_formatting_.pop_back();
        if (was_marker) break;
    }
}

void TreeBuilder::close_formatting_element(std::string_view tag) {
    // WHATWG HTML §13.2.6.4.7 — Adoption Agency Algorithm (up to 8 outer iterations).
    auto find_afe_by_tag = [&]() -> std::optional<size_t> {
        for (size_t i = active_formatting_.size(); i-- > 0;) {
            const auto& e = active_formatting_[i];
            if (!e) break;
            if (e->tag == tag) return i;
        }
        return std::nullopt;
    };
    auto find_afe_by_node = [&](dom::NodeId id) -> std::optional<size_t> {
        for (size_t i = active_formatting_.size(); i-- > 0;) {
            if (active_formatting_[i] && active_formatting_[i]->node == id) return i;
        }
        return std::nullopt;
    };
    auto find_stack = [&](dom::NodeId id) -> std::optional<size_t> {
        for (size_t i = 0; i < stack_.size(); ++i) {
            if (stack_[i] == id) return i;
        }
        return std::nullopt;
    };

    if (!stack_.empty() && current_tag() == tag && !find_afe_by_node(current_node())) {
        stack_.pop_back();
        return;
    }

    for (int outer = 0; outer < 8; ++outer) {
        const auto afe_idx = find_afe_by_tag();
        if (!afe_idx) {
            // Fall back to "any other end tag" when not in active formatting list.
            for (size_t i = stack_.size(); i-- > 0;) {
                const std::string_view open = doc_.tag_name(stack_[i]);
                if (open == tag) {
                    generate_implied_end_tags(tag);
                    while (stack_.size() > i) stack_.pop_back();
                    return;
                }
                if (is_special_element(open)) return;
            }
            return;
        }

        const dom::NodeId formatting = active_formatting_[*afe_idx]->node;
        const auto fmt_stack_idx = find_stack(formatting);
        if (!fmt_stack_idx) {
            active_formatting_.erase(active_formatting_.begin() + *afe_idx);
            return;
        }
        if (!in_scope(Scope::kDefault, tag)) {
            ++parse_errors_;
            return;
        }

        // Furthest block: lowest (closest to top of stack is later, spec defines
        // "topmost node ... that is lower in the stack than formatting element",
        // i.e. the FIRST special element after formatting element).
        std::optional<size_t> fb_idx;
        for (size_t i = *fmt_stack_idx + 1; i < stack_.size(); ++i) {
            if (is_special_element(doc_.tag_name(stack_[i]))) {
                fb_idx = i;
                break;
            }
        }
        if (!fb_idx) {
            stack_.resize(*fmt_stack_idx);
            active_formatting_.erase(active_formatting_.begin() + *afe_idx);
            return;
        }

        if (*fmt_stack_idx == 0) return;  // defensive; html is never formatting
        const dom::NodeId common_ancestor = stack_[*fmt_stack_idx - 1];
        const dom::NodeId furthest_block = stack_[*fb_idx];
        size_t bookmark = *afe_idx;

        dom::NodeId last_node = furthest_block;
        size_t node_idx = *fb_idx;
        int inner = 0;
        while (node_idx > 0) {
            ++inner;
            --node_idx;
            const dom::NodeId node = stack_[node_idx];
            if (node == formatting) break;

            auto node_afe = find_afe_by_node(node);
            if (inner > 3 && node_afe) {
                if (*node_afe < bookmark) --bookmark;
                active_formatting_.erase(active_formatting_.begin() + *node_afe);
                node_afe.reset();
            }
            if (!node_afe) {
                stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(node_idx));
                continue;
            }
            const dom::ElementData copy = *doc_.as_element(node);
            const dom::NodeId replacement = create_element_copy(copy);
            active_formatting_[*node_afe]->node = replacement;
            stack_[node_idx] = replacement;
            if (last_node == furthest_block) bookmark = *node_afe + 1;
            doc_.append_child(replacement, last_node);  // detaches last_node first
            last_node = replacement;
        }

        // Insert last_node at the appropriate place with common_ancestor override.
        const InsertionPoint loc = insertion_location_for(common_ancestor, /*foster_parenting=*/true);
        if (loc.before) {
            doc_.insert_before(loc.parent, last_node, loc.before);
        } else {
            doc_.append_child(loc.parent, last_node);
        }

        const dom::ElementData fmt_copy = *doc_.as_element(formatting);
        const dom::NodeId new_formatting = create_element_copy(fmt_copy);
        while (dom::NodeId child = doc_.first_child(furthest_block)) {
            doc_.append_child(new_formatting, child);
        }
        doc_.append_child(furthest_block, new_formatting);

        if (const auto old_afe = find_afe_by_node(formatting)) {
            if (*old_afe < bookmark) --bookmark;
            active_formatting_.erase(active_formatting_.begin() +
                                     static_cast<std::ptrdiff_t>(*old_afe));
        }
        if (bookmark > active_formatting_.size()) bookmark = active_formatting_.size();
        active_formatting_.insert(
            active_formatting_.begin() + static_cast<std::ptrdiff_t>(bookmark),
            FormattingEntry{new_formatting, fmt_copy.tag_name, fmt_copy.attributes});

        if (const auto old_stack = find_stack(formatting)) {
            stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(*old_stack));
        }
        if (const auto fb_now = find_stack(furthest_block)) {
            stack_.insert(stack_.begin() + static_cast<std::ptrdiff_t>(*fb_now + 1),
                          new_formatting);
        }
    }
}

dom::Document parse_html(std::string_view source, ParserOptions options) {
    TreeBuilder builder(source, options);
    return builder.parse();
}

}  // namespace toy::html

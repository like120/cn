// Phase 2 — HTML5 subset Tree Builder (WHATWG HTML §13.2.6).
//
// Guarantees on ANY input (well-formed, truncated, or misnested):
//   * Produces #document > html > (head, body) with a valid acyclic DOM.
//   * Implicitly closes p/li/dt/dd/headings/options/table cells per scope rules.
//   * Reconstructs active formatting elements (<b>, <i>, ...) across blocks and
//     misnested end tags via the Active Formatting Elements list.
//
// Documented simplifications vs full WHATWG:
//   * Full Adoption Agency Algorithm (up to 8 outer iterations) and Active
//     Formatting Elements reconstruction (with Noah's Ark clause) are implemented.
//   * Script data escaped/double-escaped states are simplified to raw text until
//     the matching "</script>" end tag.
//   * Foreign content (SVG/MathML) is parsed as generic HTML elements.
//   * Open-element stack is capped at ParserOptions::max_open_elements (512 by
//     default, matching Blink's nesting cap) to bound memory on hostile input.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "toy/dom/document.hpp"
#include "toy/html/tokenizer.hpp"

namespace toy::html {

struct ParserOptions {
    size_t max_open_elements = 512;
    bool scripting_enabled = true;
};

class TreeBuilder {
public:
    explicit TreeBuilder(std::string_view source, ParserOptions options = {});

    dom::Document parse();

    bool quirks_mode() const { return quirks_mode_; }
    size_t parse_errors() const { return parse_errors_; }
    dom::NodeId html_element() const { return html_; }
    dom::NodeId head_element() const { return head_; }
    dom::NodeId body_element() const { return body_; }

private:
    enum class InsertionMode {
        kInitial,
        kBeforeHtml,
        kBeforeHead,
        kInHead,
        kAfterHead,
        kInBody,
        kText,
        kAfterBody,
        kAfterAfterBody,
    };

    enum class Scope { kDefault, kListItem, kButton, kTable };

    struct FormattingEntry {
        dom::NodeId node;
        std::string tag;
        std::vector<dom::Attribute> attributes;
    };

    // Returns true when the token must be reprocessed in the updated mode.
    bool dispatch(const Token& token);
    bool in_initial(const Token& t);
    bool in_before_html(const Token& t);
    bool in_before_head(const Token& t);
    bool in_head(const Token& t);
    bool in_after_head(const Token& t);
    bool in_body(const Token& t);
    bool in_after_body(const Token& t);

    void handle_start_tag_in_body(const Token& t);
    void handle_end_tag_in_body(const Token& t);
    void enter_text_mode(ContentModel model, InsertionMode return_mode);

    dom::NodeId current_node() const;
    std::string_view current_tag() const;

    struct InsertionPoint {
        dom::NodeId parent;
        dom::NodeId before = dom::kNullNode;
    };
    InsertionPoint insertion_location(bool foster_parenting = false) const;
    InsertionPoint insertion_location_for(dom::NodeId target, bool foster_parenting) const;
    dom::NodeId create_element_copy(const dom::ElementData& source);

    dom::NodeId insert_element(const Token& t, bool push = true, bool foster = false);
    dom::NodeId insert_element_for(std::string_view tag, bool push = true);
    void insert_text(std::string_view text);
    void insert_comment(std::string_view data, dom::NodeId target = dom::kNullNode);
    void merge_missing_attributes(dom::NodeId target, const std::vector<dom::Attribute>& attrs);

    bool in_scope(Scope scope, std::string_view tag) const;
    bool in_scope_pred(Scope scope, bool (*pred)(std::string_view)) const;
    static bool is_scope_boundary(Scope scope, std::string_view tag);

    void generate_implied_end_tags(std::string_view except = "", bool thorough = false);
    void close_p_element();
    void pop_until(std::string_view tag);
    void clear_stack_to_context(std::initializer_list<std::string_view> stop_tags);

    void reconstruct_formatting();
    void push_formatting_marker();
    void clear_formatting_to_marker();
    void close_formatting_element(std::string_view tag);

    Tokenizer tokenizer_;
    dom::Document doc_;
    ParserOptions options_;
    InsertionMode mode_ = InsertionMode::kInitial;
    InsertionMode original_mode_ = InsertionMode::kInitial;
    std::vector<dom::NodeId> stack_;
    std::vector<std::optional<FormattingEntry>> active_formatting_;

    dom::NodeId html_ = dom::kNullNode;
    dom::NodeId head_ = dom::kNullNode;
    dom::NodeId body_ = dom::kNullNode;
    bool quirks_mode_ = false;
    bool skip_next_lf_ = false;
    size_t parse_errors_ = 0;
};

dom::Document parse_html(std::string_view source, ParserOptions options = {});

}  // namespace toy::html

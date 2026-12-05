// Phase 3 — CSS stylesheet, selector, and declaration parser.
//
// Error recovery follows CSS Syntax Level 3 / CSS2.1 §4.1–4.2:
//   * Invalid declarations are dropped and skipped to the next top-level ';' or
//     closing '}', respecting (), [], {} nesting and strings.
//   * A syntax error in a selector list invalidates the whole qualified rule
//     (CSS2.1 §4.1.7), except inside forgiving :is() / :where() lists.
//   * Unknown at-rules are skipped through their balanced block or ';'.
//   * Shorthands (margin/padding/border/background/font/text-decoration) are
//     expanded into canonical longhands at parse time; longhands declared later
//     in the same block therefore override earlier shorthands naturally.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "toy/css/property.hpp"
#include "toy/css/selector.hpp"
#include "toy/css/tokenizer.hpp"

namespace toy::css {

struct Declaration {
    PropertyId id = PropertyId::kInvalid;
    std::string custom_name;  // non-empty only when id == PropertyId::kCustomProperty
    CssValue value = Keyword{"initial"};
    bool important = false;
};

struct MediaCondition {
    std::string feature;  // min-width | max-width | width | min-height | max-height | height
    double value_px = 0.0;
};

struct MediaQuery {
    bool negated = false;
    std::string media_type = "all";  // all | screen | print
    std::vector<MediaCondition> conditions;  // AND-ed

    bool matches(double viewport_width, double viewport_height) const;
    std::string to_string() const;
};

struct StyleRule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> declarations;
    uint64_t order = 0;  // monotonically increasing within the stylesheet
};

struct ImportRule {
    std::string url;
    std::optional<MediaQuery> media;
    uint64_t order = 0;
};

struct MediaRule {
    MediaQuery query;
    std::vector<struct RuleWrapper> rules;
    uint64_t order = 0;
};

// Wrapper so Rule can recursively hold MediaRule containing more rules.
struct RuleWrapper;

struct Stylesheet {
    std::vector<RuleWrapper> rules;
    std::string source_url;
    size_t parse_errors = 0;
};

struct RuleWrapper {
    std::variant<StyleRule, MediaRule, ImportRule> data;
    RuleWrapper(StyleRule r) : data(std::move(r)) {}
    RuleWrapper(MediaRule r) : data(std::move(r)) {}
    RuleWrapper(ImportRule r) : data(std::move(r)) {}
};

// A style rule paired with its flattened cascade position (sheet_index, rule_order).
struct MatchedRuleRef {
    const StyleRule* rule = nullptr;
    uint64_t cascade_order = 0;
};

// Flattens matching @media rules (depth-first, source order) for the given viewport.
std::vector<MatchedRuleRef> collect_active_rules(const Stylesheet& sheet, size_t sheet_index,
                                                 double viewport_width, double viewport_height);

// Parses a standalone media query string (used by <link media>, <style media>, JS matchMedia).
std::optional<MediaQuery> parse_media_query(std::string_view text);

class CssParser {
public:
    explicit CssParser(std::string_view source);

    Stylesheet parse_stylesheet(std::string source_url = "");
    std::vector<Declaration> parse_declaration_list();

    // Parses a standalone selector list (used by JS querySelector / tests).
    std::optional<std::vector<ComplexSelector>> parse_selector_list();
    size_t parse_errors() const { return errors_; }

    // Parses one media query and requires full consumption of the input.
    std::optional<MediaQuery> parse_single_media_query();

private:
    CssToken next_non_ws();
    void skip_ws();
    std::vector<RuleWrapper> parse_rule_list();

    std::optional<ComplexSelector> parse_complex_selector(bool stop_at_paren);
    std::optional<CompoundSelector> parse_compound_selector();
    std::optional<SimpleSelector> parse_attribute_selector();
    std::optional<SimpleSelector> parse_pseudo_selector();
    std::optional<std::vector<ComplexSelector>> parse_selector_list_until(bool stop_at_paren,
                                                                          bool forgiving);

    bool consume_block_open();
    void skip_balanced_block();  // assumes opening '{' already consumed

    std::optional<std::vector<Declaration>> parse_declarations_resilient();
    std::vector<CssToken> collect_declaration_tokens();
    bool append_expanded_declaration(std::string_view property, const CssValue& value,
                                     bool important, std::vector<Declaration>& out);

    std::optional<MediaQuery> parse_media_query_list();
    bool parse_media_feature(MediaCondition& out);

    CssTokenizer tz_;
    uint64_t next_order_ = 0;
    size_t errors_ = 0;
    size_t depth_ = 0;  // selector/function nesting guard
};

Stylesheet parse_css(std::string_view source, std::string source_url = "");
std::vector<Declaration> parse_inline_style(std::string_view source);
std::optional<std::vector<ComplexSelector>> parse_selectors(std::string_view source);

// Converts a sequence of value tokens (without trailing !important) into a CssValue.
std::optional<CssValue> tokens_to_value(const std::vector<CssToken>& tokens);

// Human-readable CSSOM dump for CLI inspection and phase demos.
std::string stylesheet_to_debug_string(const Stylesheet& sheet);

}  // namespace toy::css

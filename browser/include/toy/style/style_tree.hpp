// Phase 4 — Style Tree construction: cascade, inheritance, computed values.
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "toy/css/parser.hpp"
#include "toy/dom/document.hpp"
#include "toy/style/computed.hpp"
#include "toy/style/matcher.hpp"

namespace toy::style {

using StyleNodeId = uint32_t;
inline constexpr StyleNodeId kNullStyleNode = 0;

struct ExternalSheet {
    dom::NodeId link_element = dom::kNullNode;
    css::Stylesheet sheet;
};

struct StyleContext {
    double viewport_width = 800.0;
    double viewport_height = 600.0;
    double dpr = 1.0;
    double initial_font_size = 16.0;  // CSS medium = 16px
    DynamicState dynamic_state{};
    // Opt-in per-element winner recording into StyleTree::cascade_log (off by default:
    // materializing deep-copied CssValues for ~85 longhands per element is diagnostic-only).
    bool record_cascade = false;
};

struct StyleNode {
    StyleNodeId id = kNullStyleNode;
    StyleNodeId parent = kNullStyleNode;
    dom::NodeId dom_node = dom::kNullNode;
    std::vector<StyleNodeId> children;
    ComputedStyle style;
    bool is_text = false;
    bool subtree_display_none = false;  // CSS2.2 §9.2.4: display:none hides entire subtree
    std::string text;
};

// Resolved property decision, exposed for debugging & regression testing.
struct CascadeRecord {
    css::PropertyId property = css::PropertyId::kInvalid;
    int origin_rank = 0;
    css::Specificity specificity{};
    bool inline_style = false;
    uint64_t source_order = 0;
    css::CssValue cascaded_value;
};

class StyleTree {
public:
    explicit StyleTree(const dom::Document& doc) : doc_(&doc) { nodes_.push_back(StyleNode{}); }

    void reserve(size_t extra_nodes) {
        nodes_.reserve(extra_nodes + 1);
        by_dom_.reserve(extra_nodes + 1);
    }
    StyleNodeId add_node(const StyleNode& node);
    StyleNodeId add_node(StyleNode&& node);
    const StyleNode& operator[](StyleNodeId id) const { return nodes_[id]; }
    StyleNode& operator[](StyleNodeId id) { return nodes_[id]; }
    StyleNodeId root() const { return root_; }
    void set_root(StyleNodeId id) { root_ = id; }
    const std::vector<StyleNode>& nodes() const { return nodes_; }
    const std::unordered_map<uint32_t, StyleNodeId>& dom_to_style() const { return by_dom_; }
    StyleNodeId style_node_for(dom::NodeId dom_id) const;
    const dom::Document& document() const { return *doc_; }

    // All declarations winning the cascade for each element (keyed by StyleNodeId).
    std::unordered_map<uint32_t, std::vector<CascadeRecord>> cascade_log;

    std::string to_debug_tree() const;

private:
    const dom::Document* doc_;
    std::vector<StyleNode> nodes_;
    StyleNodeId root_ = kNullStyleNode;
    std::unordered_map<uint32_t, StyleNodeId> by_dom_;
};

// Built-in UA stylesheet (HTML Standard §15 rendering defaults, simplified).
const css::Stylesheet& ua_stylesheet();

// Collects UA rules + presentational hints + external <link> sheets (in document
// order) + <style> elements (in document order) + inline style attributes.
// `inline_style_sheets` (keyed by <style> NodeId.index) optionally supplies pre-loaded
// <style> sheets whose @import rules were already expanded by Phase 7 DocumentLoader.
StyleTree build_style_tree(
    const dom::Document& doc, const std::vector<ExternalSheet>& external_sheets = {},
    const StyleContext& ctx = {},
    const std::unordered_map<uint32_t, css::Stylesheet>* inline_style_sheets = nullptr);

// Phase 10.2 — Cached author rule index (self-referential: RuleSet points into
// owned_sheets / external_sheets; heap-allocated and non-copyable/non-movable).
struct AuthorStyles {
    AuthorStyles() = default;
    AuthorStyles(const AuthorStyles&) = delete;
    AuthorStyles& operator=(const AuthorStyles&) = delete;

    std::deque<std::pair<dom::NodeId, css::Stylesheet>> owned_sheets;
    std::vector<css::MatchedRuleRef> active_rules;
    RuleSet rules;
    bool selects_style_attr = false;  // any [style...] attribute selector in any sheet
    double viewport_width = 0.0;
    double viewport_height = 0.0;
};

std::unique_ptr<AuthorStyles> assemble_author_styles(
    const dom::Document& doc, const std::vector<ExternalSheet>& external_sheets,
    const StyleContext& ctx,
    const std::unordered_map<uint32_t, css::Stylesheet>* inline_style_sheets = nullptr);

StyleTree build_style_tree_with_rules(const dom::Document& doc, const AuthorStyles& author,
                                      const StyleContext& ctx);

// Recomputes ComputedStyles in place for `subtree_root` and its StyleTree descendants,
// preserving all StyleNodeIds / parent / children links. Returns false (without leaving
// inconsistent structure flags) if subtree restyle is unsafe (e.g. [style] selectors,
// missing node, or a display:none visibility flip) so the caller falls back to a full
// build_style_tree_with_rules(). On success, `*geometry_changed` reports whether any
// updated node's layout-affecting computed style changed.
bool restyle_subtree_in_place(StyleTree& tree, dom::NodeId subtree_root,
                              const AuthorStyles& author, const StyleContext& ctx,
                              bool* geometry_changed);

// Computes a single element's style given its parent's computed style (nullptr
// for root). Reused by Phase 8 when JS mutates classes / inline styles.
ComputedStyle compute_element_style(
    const dom::Document& doc, dom::NodeId element, const ComputedStyle* parent_style,
    const ComputedStyle& root_style, const RuleSet& author_rules,
    const RuleSet& ua_rules, const StyleContext& ctx,
    std::vector<CascadeRecord>* log = nullptr, const Bloom128* ancestors_hint = nullptr);

ComputedStyle compute_element_style(
    const dom::Document& doc, dom::NodeId element, const ComputedStyle* parent_style,
    const ComputedStyle& root_style, const std::vector<css::MatchedRuleRef>& active_rules,
    const css::Stylesheet& ua_sheet, const StyleContext& ctx,
    std::vector<CascadeRecord>* log = nullptr);

}  // namespace toy::style

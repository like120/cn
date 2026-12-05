// Phase 4 — Right-to-left CSS selector matching against the DOM.
// Also reused by JavaScript DOM bindings (querySelector / matches / closest).
#pragma once

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "toy/css/parser.hpp"
#include "toy/css/selector.hpp"
#include "toy/dom/document.hpp"
#include "toy/util/string.hpp"

namespace toy::style {

struct DynamicState {
    dom::NodeId hovered = dom::kNullNode;
    dom::NodeId active = dom::kNullNode;
    dom::NodeId focused = dom::kNullNode;
    bool is_visited(dom::NodeId) const { return false; }  // history hook (Phase 8)
};

bool matches_compound(const dom::Document& doc, dom::NodeId element,
                      const css::CompoundSelector& compound,
                      const DynamicState& state = {});

bool matches_selector(const dom::Document& doc, dom::NodeId element,
                      const css::ComplexSelector& selector,
                      const DynamicState& state = {});

// Returns specificity of the highest-specificity matching selector in `selectors`,
// or nullopt when none match (CSS Cascade: multi-selector rules use max matching).
std::optional<css::Specificity> matching_specificity(
    const dom::Document& doc, dom::NodeId element,
    const std::vector<css::ComplexSelector>& selectors,
    const DynamicState& state = {});

// DOM querySelectorAll / querySelector (selectors_api). Returns invalid NodeId /
// empty vector when selector text is syntactically invalid; sets `*valid` = false.
std::vector<dom::NodeId> query_selector_all(const dom::Document& doc, dom::NodeId scope_root,
                                            std::string_view selector_text,
                                            bool* valid = nullptr,
                                            const DynamicState& state = {});
dom::NodeId query_selector(const dom::Document& doc, dom::NodeId scope_root,
                           std::string_view selector_text, bool* valid = nullptr,
                           const DynamicState& state = {});

// ---- Phase 10.2: Rightmost-subject RuleSet bucketing ----

// 128-bit Bloom filter over ancestor (tag, #id, .class) keys (Servo-style RuleHashes).
// Only top-level conjunctive keys along pure ancestor/child chains are inserted, so
// `contains()` can produce false positives (falls through to full match) but NEVER
// false negatives, even with :is() / :where() / :not() / sibling combinators.
struct Bloom128 {
    uint64_t lo = 0;
    uint64_t hi = 0;

    bool contains(Bloom128 req) const {
        return (lo & req.lo) == req.lo && (hi & req.hi) == req.hi;
    }
    Bloom128& operator|=(Bloom128 o) {
        lo |= o.lo;
        hi |= o.hi;
        return *this;
    }
    Bloom128 operator|(Bloom128 o) const { return Bloom128{lo | o.lo, hi | o.hi}; }
};

enum class SelectorKeySalt : uint8_t { kTag = 1, kId = 2, kClass = 3, kAttrEquals = 4 };
Bloom128 bloom_key(SelectorKeySalt salt, std::string_view value);
// Hashes (ascii_lower(name), 0xFF, exact value) with no temporary std::string.
Bloom128 bloom_key_pair(SelectorKeySalt salt, std::string_view name, std::string_view value);
Bloom128 element_self_bloom(const dom::Document& doc, dom::NodeId element);
Bloom128 selector_required_ancestors(const css::ComplexSelector& sel);
// Conjunctive top-level keys required on the rightmost (subject) compound itself:
// type + #id + .class + case-sensitive [attr="value"]. Zero false negatives.
Bloom128 selector_required_self(const css::ComplexSelector& sel);
Bloom128 compute_ancestor_bloom(const dom::Document& doc, dom::NodeId element);

enum class BucketKeyKind { kUniversal, kId, kClass, kTag };

struct BucketKey {
    BucketKeyKind kind = BucketKeyKind::kUniversal;
    std::string value;  // empty for kUniversal
};

// Extracts a necessary condition from the rightmost compound (subject) of `sel`:
// top-level #id > .class > type. Selectors whose subject has no top-level
// id/class/type (e.g. `*`, `[attr]`, `:hover`, `:is(.a, #b)`, `:not(.x)`) fall
// back to kUniversal so disjunctive/negated pseudo-classes are never missed.
BucketKey selector_bucket_key(const css::ComplexSelector& sel);

struct BucketedSelector {
    const css::StyleRule* rule = nullptr;
    const css::ComplexSelector* selector = nullptr;
    uint64_t cascade_order = 0;
    Bloom128 required_ancestors{};
    Bloom128 required_self{};
};

// Indexes each (rule, complex-selector) pair into EXACTLY ONE bucket keyed by its
// subject compound. Visiting the buckets for an element's id, classes, tag and
// universal therefore tests each selector at most once with zero dedup overhead.
class RuleSet {
public:
    using StrHash = util::TransparentStringHash;
    using BucketMap =
        std::unordered_map<std::string, std::vector<BucketedSelector>, StrHash, std::equal_to<>>;

    RuleSet() = default;
    explicit RuleSet(std::span<const css::MatchedRuleRef> rules) { build(rules); }

    void build(std::span<const css::MatchedRuleRef> rules);
    bool empty() const { return selector_count_ == 0; }
    size_t selector_count() const { return selector_count_; }

    template <typename Fn>
    void for_each_candidate(const dom::Document& doc, dom::NodeId element,
                            Bloom128 ancestors, Fn&& fn) const {
        const Bloom128 self = element_self_bloom(doc, element);
        auto visit = [&](const std::vector<BucketedSelector>& v) {
            for (const auto& bs : v) {
                if (self.contains(bs.required_self) && ancestors.contains(bs.required_ancestors)) {
                    fn(bs);
                }
            }
        };
        visit(universal_);
        if (const auto* el = doc.as_element(element)) {
            if (el->has_id_attr && !el->id_cache.empty()) {
                if (auto it = by_id_.find(el->id_cache); it != by_id_.end()) visit(it->second);
            }
            el->for_each_class([&](std::string_view token) {
                if (auto it = by_class_.find(token); it != by_class_.end()) visit(it->second);
            });
        }
        if (auto it = by_tag_.find(doc.tag_name(element)); it != by_tag_.end()) visit(it->second);
    }

    template <typename Fn>
    void for_each_candidate(const dom::Document& doc, dom::NodeId element, Fn&& fn) const {
        for_each_candidate(doc, element, compute_ancestor_bloom(doc, element),
                           std::forward<Fn>(fn));
    }

    const std::vector<BucketedSelector>& universal() const { return universal_; }
    const BucketMap& by_id() const { return by_id_; }
    const BucketMap& by_class() const { return by_class_; }
    const BucketMap& by_tag() const { return by_tag_; }

private:
    size_t selector_count_ = 0;
    std::vector<BucketedSelector> universal_;
    BucketMap by_id_;
    BucketMap by_class_;
    BucketMap by_tag_;
};

}  // namespace toy::style

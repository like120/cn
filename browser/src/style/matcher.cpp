#include "toy/style/matcher.hpp"

#include <algorithm>

#include "toy/css/parser.hpp"
#include "toy/util/string.hpp"

namespace toy::style {

namespace {

dom::NodeId prev_element_sibling(const dom::Document& doc, dom::NodeId el) {
    dom::NodeId sib = doc.prev_sibling(el);
    while (sib && !doc.as_element(sib)) sib = doc.prev_sibling(sib);
    return sib;
}

dom::NodeId next_element_sibling(const dom::Document& doc, dom::NodeId el) {
    dom::NodeId sib = doc.next_sibling(el);
    while (sib && !doc.as_element(sib)) sib = doc.next_sibling(sib);
    return sib;
}

bool attr_value_equals(std::string_view actual, std::string_view expected, bool ci) {
    return ci ? util::ascii_iequals(actual, expected) : actual == expected;
}

bool match_attribute(const dom::Document& doc, dom::NodeId el, const css::AttributeSelector& a) {
    const auto raw = doc.get_attribute(el, a.name);
    if (!raw) return false;
    const std::string_view actual = *raw;
    const std::string_view expected = a.value;
    const bool ci = a.case_insensitive;
    switch (a.op) {
        case css::AttrOp::kExists:
            return true;
        case css::AttrOp::kEquals:
            return attr_value_equals(actual, expected, ci);
        case css::AttrOp::kIncludes: {
            // Selectors 3 §6.3.1: empty value or value containing whitespace never matches.
            if (expected.empty() ||
                std::any_of(expected.begin(), expected.end(), util::is_ascii_whitespace)) {
                return false;
            }
            for (std::string_view word : util::split_ascii_whitespace(actual)) {
                if (attr_value_equals(word, expected, ci)) return true;
            }
            return false;
        }
        case css::AttrOp::kDashMatch:
            if (attr_value_equals(actual, expected, ci)) return true;
            return actual.size() > expected.size() && actual[expected.size()] == '-' &&
                   attr_value_equals(actual.substr(0, expected.size()), expected, ci);
        case css::AttrOp::kPrefix:
            // Selectors 3 §6.3.2: empty substring never matches ^=, $=, *=.
            return !expected.empty() && actual.size() >= expected.size() &&
                   attr_value_equals(actual.substr(0, expected.size()), expected, ci);
        case css::AttrOp::kSuffix:
            return !expected.empty() && actual.size() >= expected.size() &&
                   attr_value_equals(actual.substr(actual.size() - expected.size()), expected, ci);
        case css::AttrOp::kSubstring:
            if (expected.empty()) return false;
            if (!ci) return actual.find(expected) != std::string_view::npos;
            const std::string la = util::to_ascii_lower(actual);
            const std::string le = util::to_ascii_lower(expected);
            return la.find(le) != std::string::npos;
    }
    return false;
}

bool match_pseudo(const dom::Document& doc, dom::NodeId el, const css::PseudoClassSelector& ps,
                  const DynamicState& state) {
    using PK = css::PseudoKind;
    switch (ps.kind) {
        case PK::kFirstChild:
            return prev_element_sibling(doc, el) == dom::kNullNode;
        case PK::kLastChild:
            return next_element_sibling(doc, el) == dom::kNullNode;
        case PK::kOnlyChild:
            return !prev_element_sibling(doc, el) && !next_element_sibling(doc, el);
        case PK::kFirstOfType:
        case PK::kLastOfType:
        case PK::kOnlyOfType: {
            const std::string_view tag = doc.tag_name(el);
            const bool first = [&] {
                for (dom::NodeId s = prev_element_sibling(doc, el); s; s = prev_element_sibling(doc, s)) {
                    if (doc.tag_name(s) == tag) return false;
                }
                return true;
            }();
            if (ps.kind == PK::kFirstOfType) return first;
            const bool last = [&] {
                for (dom::NodeId s = next_element_sibling(doc, el); s; s = next_element_sibling(doc, s)) {
                    if (doc.tag_name(s) == tag) return false;
                }
                return true;
            }();
            return ps.kind == PK::kLastOfType ? last : (first && last);
        }
        case PK::kNthChild:
        case PK::kNthLastChild:
        case PK::kNthOfType: {
            const dom::NodeId parent = doc.parent(el);
            if (!parent) return false;
            int index = 0;
            if (ps.kind == PK::kNthLastChild) {
                index = 1;
                for (dom::NodeId s = next_element_sibling(doc, el); s; s = next_element_sibling(doc, s)) ++index;
            } else if (ps.kind == PK::kNthOfType) {
                index = 1;
                const std::string_view tag = doc.tag_name(el);
                for (dom::NodeId s = prev_element_sibling(doc, el); s; s = prev_element_sibling(doc, s)) {
                    if (doc.tag_name(s) == tag) ++index;
                }
            } else {
                index = 1;
                for (dom::NodeId s = prev_element_sibling(doc, el); s; s = prev_element_sibling(doc, s)) ++index;
            }
            return ps.nth.matches(index);
        }
        case PK::kRoot:
            return doc.parent(el) == doc.root();
        case PK::kEmpty:
            // Selectors 3: no element children and no non-empty text nodes at all
            // (even whitespace text makes an element non-empty; comments ignored).
            for (dom::NodeId c : doc.children(el)) {
                if (doc.as_element(c)) return false;
                if (const auto* t = doc.as_text(c); t && !t->data.empty()) return false;
            }
            return true;
        case PK::kNot:
            for (const auto& sub : ps.sub_selectors) {
                if (matches_selector(doc, el, sub, state)) return false;
            }
            return true;
        case PK::kIs:
        case PK::kWhere:
            for (const auto& sub : ps.sub_selectors) {
                if (matches_selector(doc, el, sub, state)) return true;
            }
            return false;
        case PK::kLink:
        case PK::kVisited: {
            const std::string_view tag = doc.tag_name(el);
            const bool link = (tag == "a" || tag == "area" || tag == "link") &&
                              doc.has_attribute(el, "href");
            if (!link) return false;
            const bool visited = state.is_visited(el);
            return ps.kind == PK::kVisited ? visited : !visited;
        }
        case PK::kHover:
            return state.hovered && doc.is_ancestor(el, state.hovered);
        case PK::kActive:
            return state.active && doc.is_ancestor(el, state.active);
        case PK::kFocus:
            return state.focused && el == state.focused;
        case PK::kDisabled:
        case PK::kEnabled: {
            const std::string_view tag = doc.tag_name(el);
            const bool control = tag == "button" || tag == "input" || tag == "select" ||
                                 tag == "textarea" || tag == "option" || tag == "optgroup" ||
                                 tag == "fieldset";
            if (!control) return false;
            const bool disabled = doc.has_attribute(el, "disabled");
            return ps.kind == PK::kDisabled ? disabled : !disabled;
        }
        case PK::kChecked: {
            const std::string_view tag = doc.tag_name(el);
            if (tag == "input") return doc.has_attribute(el, "checked");
            if (tag == "option") return doc.has_attribute(el, "selected");
            return false;
        }
        case PK::kPseudoElement:
        case PK::kUnknown:
            return false;
    }
    return false;
}

bool match_from(const dom::Document& doc, dom::NodeId el, const css::ComplexSelector& sel,
                size_t compound_idx, const DynamicState& state) {
    if (!matches_compound(doc, el, sel.compounds[compound_idx], state)) return false;
    if (compound_idx == 0) return true;

    const css::Combinator comb = sel.combinators[compound_idx - 1];
    const size_t prev_idx = compound_idx - 1;
    switch (comb) {
        case css::Combinator::kChild: {
            const dom::NodeId p = doc.parent(el);
            return p && doc.as_element(p) && match_from(doc, p, sel, prev_idx, state);
        }
        case css::Combinator::kDescendant: {
            for (dom::NodeId p = doc.parent(el); p && doc.as_element(p); p = doc.parent(p)) {
                if (match_from(doc, p, sel, prev_idx, state)) return true;
            }
            return false;
        }
        case css::Combinator::kNextSibling: {
            const dom::NodeId sib = prev_element_sibling(doc, el);
            return sib && match_from(doc, sib, sel, prev_idx, state);
        }
        case css::Combinator::kSubsequentSibling: {
            for (dom::NodeId s = prev_element_sibling(doc, el); s; s = prev_element_sibling(doc, s)) {
                if (match_from(doc, s, sel, prev_idx, state)) return true;
            }
            return false;
        }
    }
    return false;
}

}  // namespace

bool matches_compound(const dom::Document& doc, dom::NodeId element,
                      const css::CompoundSelector& compound, const DynamicState& state) {
    if (!doc.as_element(element)) return false;
    // Two-pass conjunction: evaluate O(1) type/#id/.class/[attr] parts before pseudo-classes
    // (:nth-child / :not / :is walk siblings or subtrees). Pure predicates, identical result.
    bool has_pseudo = false;
    for (const auto& part : compound.parts) {
        if (std::holds_alternative<css::PseudoClassSelector>(part)) {
            has_pseudo = true;
            continue;
        }
        if (const auto* t = std::get_if<css::TypeSelector>(&part)) {
            if (t->tag != "*" && doc.tag_name(element) != t->tag) return false;
        } else if (const auto* id = std::get_if<css::IdSelector>(&part)) {
            if (doc.element_id(element) != id->id) return false;
        } else if (const auto* cl = std::get_if<css::ClassSelector>(&part)) {
            if (!doc.has_class(element, cl->name)) return false;
        } else if (const auto* at = std::get_if<css::AttributeSelector>(&part)) {
            if (!match_attribute(doc, element, *at)) return false;
        }
    }
    if (has_pseudo) {
        for (const auto& part : compound.parts) {
            if (const auto* ps = std::get_if<css::PseudoClassSelector>(&part)) {
                if (!match_pseudo(doc, element, *ps, state)) return false;
            }
        }
    }
    return true;
}

bool matches_selector(const dom::Document& doc, dom::NodeId element,
                      const css::ComplexSelector& selector, const DynamicState& state) {
    if (selector.compounds.empty() || !doc.as_element(element)) return false;
    return match_from(doc, element, selector, selector.compounds.size() - 1, state);
}

std::optional<css::Specificity> matching_specificity(
    const dom::Document& doc, dom::NodeId element,
    const std::vector<css::ComplexSelector>& selectors, const DynamicState& state) {
    std::optional<css::Specificity> best;
    for (const auto& sel : selectors) {
        if (matches_selector(doc, element, sel, state)) {
            if (!best || sel.specificity > *best) best = sel.specificity;
        }
    }
    return best;
}

std::vector<dom::NodeId> query_selector_all(const dom::Document& doc, dom::NodeId scope_root,
                                            std::string_view selector_text, bool* valid,
                                            const DynamicState& state) {
    auto selectors = css::parse_selectors(selector_text);
    if (valid) *valid = selectors.has_value();
    if (!selectors) return {};
    if (!scope_root) scope_root = doc.root();
    std::vector<dom::NodeId> out;
    for (dom::NodeId id : doc.descendants(scope_root, /*include_root=*/true)) {
        if (!doc.as_element(id)) continue;
        for (const auto& sel : *selectors) {
            if (matches_selector(doc, id, sel, state)) {
                out.push_back(id);
                break;
            }
        }
    }
    return out;
}

dom::NodeId query_selector(const dom::Document& doc, dom::NodeId scope_root,
                           std::string_view selector_text, bool* valid,
                           const DynamicState& state) {
    auto selectors = css::parse_selectors(selector_text);
    if (valid) *valid = selectors.has_value();
    if (!selectors) return dom::kNullNode;
    if (!scope_root) scope_root = doc.root();
    for (dom::NodeId id : doc.descendants(scope_root, /*include_root=*/true)) {
        if (!doc.as_element(id)) continue;
        for (const auto& sel : *selectors) {
            if (matches_selector(doc, id, sel, state)) return id;
        }
    }
    return dom::kNullNode;
}

namespace {

Bloom128 bloom_finish(uint64_t h) {
    // splitmix64 finalizer for avalanche across all bit positions.
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return Bloom128{1ULL << (h & 63U), 1ULL << ((h >> 6) & 63U)};
}

// Exact case-sensitive [name="value"] is a conjunctive necessary condition. Presence-only,
// ~=, |=, ^=, $=, *= and `i`-flag selectors never contribute keys (could false-negative).
Bloom128 attr_equals_key(const css::AttributeSelector& a) {
    if (a.op != css::AttrOp::kEquals || a.case_insensitive) return {};
    return bloom_key_pair(SelectorKeySalt::kAttrEquals, a.name, a.value);
}

}  // namespace

Bloom128 bloom_key(SelectorKeySalt salt, std::string_view value) {
    uint64_t h = 14695981039346656037ULL ^ (static_cast<uint64_t>(salt) * 0x9E3779B97F4A7C15ULL);
    for (unsigned char c : value) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return bloom_finish(h);
}

Bloom128 bloom_key_pair(SelectorKeySalt salt, std::string_view name, std::string_view value) {
    uint64_t h = 14695981039346656037ULL ^ (static_cast<uint64_t>(salt) * 0x9E3779B97F4A7C15ULL);
    auto mix = [&](uint8_t c) {
        h ^= c;
        h *= 1099511628211ULL;
    };
    for (unsigned char c : name) {
        mix(c >= 'A' && c <= 'Z' ? static_cast<uint8_t>(c + 32) : c);
    }
    mix(0xFF);  // separator cannot appear in ASCII attribute names
    for (unsigned char c : value) mix(c);
    return bloom_finish(h);
}

Bloom128 element_self_bloom(const dom::Document& doc, dom::NodeId element) {
    Bloom128 out;
    const auto* el = doc.as_element(element);
    if (!el) return out;
    out |= bloom_key(SelectorKeySalt::kTag, el->tag_name);
    if (el->has_id_attr && !el->id_cache.empty()) {
        out |= bloom_key(SelectorKeySalt::kId, el->id_cache);
    }
    el->for_each_class([&](std::string_view token) {
        out |= bloom_key(SelectorKeySalt::kClass, token);
    });
    for (const auto& attr : el->attributes) {
        out |= bloom_key_pair(SelectorKeySalt::kAttrEquals, attr.name, attr.value);
    }
    return out;
}

Bloom128 selector_required_ancestors(const css::ComplexSelector& sel) {
    Bloom128 req;
    if (sel.compounds.size() < 2) return req;
    for (size_t idx = sel.compounds.size() - 1; idx > 0; --idx) {
        const css::Combinator comb = sel.combinators[idx - 1];
        if (comb == css::Combinator::kNextSibling || comb == css::Combinator::kSubsequentSibling) {
            break;  // left of a sibling combinator is not guaranteed to be an ancestor
        }
        for (const auto& part : sel.compounds[idx - 1].parts) {
            if (const auto* id = std::get_if<css::IdSelector>(&part)) {
                if (!id->id.empty()) req |= bloom_key(SelectorKeySalt::kId, id->id);
            } else if (const auto* cl = std::get_if<css::ClassSelector>(&part)) {
                if (!cl->name.empty()) req |= bloom_key(SelectorKeySalt::kClass, cl->name);
            } else if (const auto* t = std::get_if<css::TypeSelector>(&part)) {
                if (t->tag != "*" && !t->tag.empty()) {
                    req |= bloom_key(SelectorKeySalt::kTag, util::to_ascii_lower(t->tag));
                }
            } else if (const auto* at = std::get_if<css::AttributeSelector>(&part)) {
                req |= attr_equals_key(*at);
            }
            // Pseudo-class parts (:is, :where, :not, :nth-*) and non-exact attribute ops
            // never add unconditional required keys by themselves.
        }
    }
    return req;
}

Bloom128 selector_required_self(const css::ComplexSelector& sel) {
    Bloom128 req;
    if (sel.compounds.empty()) return req;
    for (const auto& part : sel.compounds.back().parts) {
        if (const auto* id = std::get_if<css::IdSelector>(&part)) {
            if (!id->id.empty()) req |= bloom_key(SelectorKeySalt::kId, id->id);
        } else if (const auto* cl = std::get_if<css::ClassSelector>(&part)) {
            if (!cl->name.empty()) req |= bloom_key(SelectorKeySalt::kClass, cl->name);
        } else if (const auto* t = std::get_if<css::TypeSelector>(&part)) {
            if (t->tag != "*" && !t->tag.empty()) {
                req |= bloom_key(SelectorKeySalt::kTag, util::to_ascii_lower(t->tag));
            }
        } else if (const auto* at = std::get_if<css::AttributeSelector>(&part)) {
            req |= attr_equals_key(*at);
        }
    }
    return req;
}

Bloom128 compute_ancestor_bloom(const dom::Document& doc, dom::NodeId element) {
    Bloom128 out;
    for (dom::NodeId p = doc.parent(element); p && doc.as_element(p); p = doc.parent(p)) {
        out |= element_self_bloom(doc, p);
    }
    return out;
}

BucketKey selector_bucket_key(const css::ComplexSelector& sel) {
    if (sel.compounds.empty()) return {};
    const auto& subject = sel.compounds.back();
    const css::ClassSelector* first_class = nullptr;
    const css::TypeSelector* first_type = nullptr;
    for (const auto& part : subject.parts) {
        if (const auto* id = std::get_if<css::IdSelector>(&part)) {
            if (!id->id.empty()) return {BucketKeyKind::kId, id->id};
        } else if (const auto* cl = std::get_if<css::ClassSelector>(&part)) {
            if (!first_class && !cl->name.empty()) first_class = cl;
        } else if (const auto* t = std::get_if<css::TypeSelector>(&part)) {
            if (!first_type && t->tag != "*" && !t->tag.empty()) first_type = t;
        }
    }
    if (first_class) return {BucketKeyKind::kClass, first_class->name};
    if (first_type) return {BucketKeyKind::kTag, util::to_ascii_lower(first_type->tag)};
    return {};
}

void RuleSet::build(std::span<const css::MatchedRuleRef> rules) {
    universal_.clear();
    by_id_.clear();
    by_class_.clear();
    by_tag_.clear();
    selector_count_ = 0;
    size_t total = 0;
    for (const auto& ref : rules) {
        if (ref.rule) total += ref.rule->selectors.size();
    }
    universal_.reserve(total / 8 + 1);
    for (const auto& ref : rules) {
        if (!ref.rule) continue;
        for (const auto& sel : ref.rule->selectors) {
            BucketedSelector bs{ref.rule, &sel, ref.cascade_order, selector_required_ancestors(sel),
                                selector_required_self(sel)};
            const BucketKey key = selector_bucket_key(sel);
            switch (key.kind) {
                case BucketKeyKind::kUniversal:
                    universal_.push_back(bs);
                    break;
                case BucketKeyKind::kId:
                    by_id_[key.value].push_back(bs);
                    break;
                case BucketKeyKind::kClass:
                    by_class_[key.value].push_back(bs);
                    break;
                case BucketKeyKind::kTag:
                    by_tag_[key.value].push_back(bs);
                    break;
            }
            ++selector_count_;
        }
    }
}

}  // namespace toy::style
